/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - AF_UNIX сокеты (Linux ABI): потоковые и датаграммные,
 * pathname и abstract namespace, socketpair, listen/accept/connect,
 * shutdown. Очереди - в ядре; poll/epoll видят готовность через
 * fd_poll_raw (sys_linux.c). Это разблокирует X11/клиент-серверные
 * Linux-программы, которым нужны unix-сокеты.
 */
#include <syscall/syscall.h>
#include <process/process.h>
#include <scheduler/scheduler.h>
#include <fs/vfs.h>
#include <mm/malloc.h>
#include <string.h>
#include <errno.h>

#define AF_UNSOCK 1
#define SOCK_STREAM_L 1
#define SOCK_DGRAM_L 2
#define SOCK_SEQPACKET_L 5
#define SOCK_NONBLOCK_L 04000
#define SOCK_CLOEXEC_L 02000000
#define O_NONBLOCK_L 04000
#define O_CLOEXEC_L 02000000

#define UNX_MAX_ADDR 108
#define UNX_ACCEPT_Q 16
#define UNX_RX_MAX (16u << 20)

#define US_CREATED 0
#define US_BOUND 1
#define US_LISTENING 2
#define US_CONNECTED 3

struct unix_dgram {
    uint8_t *data;
    uint32_t len;
    char from[UNX_MAX_ADDR]; /* ключ отправителя, пусто = без адреса */
    struct open_file_desc **fds; /* SCM_RIGHTS вместе с датаграммой (или NULL) */
    int nfds;
    struct unix_dgram *next;
};

/* SCM_RIGHTS на потоке: дескрипторы привязаны к смещению в потоке байт
 * (rx_written на момент отправки). Доставляются recvmsg, который дочитал
 * до этого смещения (или пустым recvmsg в точке смещения). */
struct scm_rec {
    uint64_t off;
    struct open_file_desc **fds;
    int nfds;
    struct scm_rec *next;
};

struct unix_sock {
    int refs;
    int type;
    int state;
    char addrkey[UNX_MAX_ADDR]; /* "@name" абстрактный или "/abs/path" */
    uint8_t *rx;
    uint32_t rx_cap, rx_head, rx_tail; /* байты [head,tail) */
    struct unix_sock *peer;
    bool peer_closed;
    bool shutdown_rd, shutdown_wr;
    struct unix_sock *accept_q[UNX_ACCEPT_Q];
    int accept_head, accept_count;
    struct unix_dgram *dg_head, *dg_tail;
    struct scm_rec *scm_head, *scm_tail; /* потоковые SCM_RIGHTS по порядку */
    struct unix_sock *next_reg;
    uint64_t rx_written;     /* байт всего принято в rx (для SCM-смещений) */
    uint64_t rx_read_total;  /* байт всего прочитано из rx */
};

static struct unix_sock *g_registry;

static struct unix_sock *sock_new(int type)
{
    struct unix_sock *s = (struct unix_sock *)calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->type = type;
    s->state = US_CREATED;
    s->refs = 1;
    return s;
}

static void sock_ref(struct unix_sock *s)
{
    if (s)
        s->refs++;
}

/* Отбросить удерживаемые ссылки на OFD (SCM_RIGHTS не доставлены). */
static void scm_drop_fds(struct open_file_desc **fds, int nfds)
{
    int i;
    if (!fds)
        return;
    for (i = 0; i < nfds; i++)
        if (fds[i])
            process_ofd_release(fds[i]);
    free(fds);
}

static void sock_free(struct unix_sock *s);

static void sock_unref(struct unix_sock *s)
{
    if (s && --s->refs <= 0)
        sock_free(s);
}

static void sock_free(struct unix_sock *s)
{
    struct unix_sock *peer;
    int i;
    /* из реестра */
    {
        struct unix_sock **pp = &g_registry;
        while (*pp) {
            if (*pp == s) {
                *pp = s->next_reg;
                break;
            }
            pp = &(*pp)->next_reg;
        }
    }
    /* висящие в очереди accept серверные концы: клиент увидит EOF */
    for (i = 0; i < s->accept_count; i++) {
        struct unix_sock *ss =
            s->accept_q[(s->accept_head + i) % UNX_ACCEPT_Q];
        if (ss) {
            ss->peer_closed = true;
            if (ss->peer) {
                ss->peer->peer_closed = true;
                ss->peer->peer = NULL;
            }
            ss->peer = NULL;
            sock_unref(ss);
        }
    }
    while (s->dg_head) {
        struct unix_dgram *d = s->dg_head;
        s->dg_head = d->next;
        scm_drop_fds(d->fds, d->nfds);
        free(d->data);
        free(d);
    }
    while (s->scm_head) {
        struct scm_rec *r = s->scm_head;
        s->scm_head = r->next;
        scm_drop_fds(r->fds, r->nfds);
        free(r);
    }
    free(s->rx);
    peer = s->peer;
    s->peer = NULL;
    free(s);
    if (peer) {
        peer->peer_closed = true;
        peer->peer = NULL;
        sock_unref(peer);
    }
}

void unix_sock_release(void *obj)
{
    sock_unref((struct unix_sock *)obj);
}

static struct open_file_desc *unix_new_ofd(struct process *p, struct unix_sock *s,
                                           uint64_t type_flags)
{
    struct open_file_desc *ofd =
        (struct open_file_desc *)calloc(1, sizeof(*ofd));
    if (!ofd)
        return NULL;
    ofd->kind = OFD_KIND_UNXSOCK;
    ofd->vfd = -1;
    ofd->lwip_sock = -1;
    ofd->refcount = 1;
    ofd->obj = s;
    ofd->flags = 0;
    if (type_flags & SOCK_NONBLOCK_L)
        ofd->flags |= O_NONBLOCK_L;
    if (type_flags & SOCK_CLOEXEC_L)
        ofd->flags |= OFD_CLOEXEC;
    (void)p;
    return ofd;
}

static struct unix_sock *ofd_unix(struct open_file_desc *ofd)
{
    if (!ofd || ofd->kind != OFD_KIND_UNXSOCK)
        return NULL;
    return (struct unix_sock *)ofd->obj;
}

static bool ofd_nonblock(struct open_file_desc *ofd)
{
    return ofd && (ofd->flags & O_NONBLOCK_L);
}

/* Сон квантами с проверкой сигналов; возвращает -EINTR. */
static int unix_sleep(void)
{
    if (signal_interruptible(sched_get_current()))
        return -EINTR;
    sched_sleep_ms(5);
    return 0;
}

/* --- адрес --- */

/* Парсит sockaddr_un из юзера в ключ: "@name" или абсолютный путь. */
static int parse_unix_addr(struct process *p, uint64_t addr, uint64_t len,
                           char out[UNX_MAX_ADDR])
{
    uint8_t raw[2 + UNX_MAX_ADDR];
    uint16_t family;
    uint64_t n;
    out[0] = 0;
    if (!addr || len < 2)
        return -EINVAL;
    n = len < sizeof(raw) ? len : sizeof(raw);
    if (sys_copy_from_user(p, raw, (const void *)(uintptr_t)addr, n) != 0)
        return -EFAULT;
    memcpy(&family, raw, 2);
    if (family != AF_UNSOCK)
        return -EAFNOSUPPORT;
    if (len <= 2)
        return -EINVAL;
    if (raw[2] == 0) {
        /* abstract: '\0' + имя без завершающего нуля обязателен */
        uint64_t namelen = len - 3;
        if (namelen >= UNX_MAX_ADDR - 1)
            namelen = UNX_MAX_ADDR - 2;
        out[0] = '@';
        memcpy(out + 1, raw + 3, namelen);
        out[1 + namelen] = 0;
        return 0;
    }
    {
        char path[UNX_MAX_ADDR];
        uint64_t pl = len - 2;
        if (pl >= sizeof(path))
            pl = sizeof(path) - 1;
        memcpy(path, raw + 2, pl);
        path[pl] = 0;
        char apath[512];
        int r = sys_make_absolute(p, path, apath, sizeof(apath));
        if (r < 0)
            return r;
        strncpy(out, apath, UNX_MAX_ADDR - 1);
        out[UNX_MAX_ADDR - 1] = 0;
        return 0;
    }
}

static struct unix_sock *registry_find(const char *key)
{
    for (struct unix_sock *s = g_registry; s; s = s->next_reg)
        if (strcmp(s->addrkey, key) == 0)
            return s;
    return NULL;
}

/* Запись адреса обратно в sockaddr_un юзера; возвращает длину. */
static int write_unix_addr(struct process *p, uint64_t addr_addr,
                           uint64_t addrlen_addr, const char *key)
{
    uint8_t raw[2 + UNX_MAX_ADDR];
    uint16_t family = AF_UNSOCK;
    uint32_t total;
    uint32_t cap = 0;
    if (!key || !key[0] || !addr_addr)
        return 0;
    if (addrlen_addr) {
        if (sys_copy_from_user(p, &cap, (const void *)(uintptr_t)addrlen_addr, 4) != 0)
            return -EFAULT;
    }
    memset(raw, 0, sizeof(raw));
    memcpy(raw, &family, 2);
    if (key[0] == '@') {
        size_t nl = strlen(key + 1);
        raw[2] = 0;
        memcpy(raw + 3, key + 1, nl);
        total = (uint32_t)(3 + nl);
    } else {
        size_t nl = strlen(key);
        memcpy(raw + 2, key, nl);
        total = (uint32_t)(2 + nl);
    }
    if (cap && total > cap)
        total = cap;
    if (sys_copy_to_user(p, (void *)(uintptr_t)addr_addr, raw, total) != 0)
        return -EFAULT;
    if (addrlen_addr) {
        uint32_t full = total;
        sys_copy_to_user(p, (void *)(uintptr_t)addrlen_addr, &full, 4);
    }
    return (int)total;
}

/* --- очередь байт (stream) --- */

static uint32_t rx_avail(struct unix_sock *s)
{
    return s->rx_tail - s->rx_head;
}

static int rx_push(struct unix_sock *s, const uint8_t *data, uint32_t len)
{
    if (s->rx_head && s->rx_tail == s->rx_cap) {
        memmove(s->rx, s->rx + s->rx_head, rx_avail(s));
        s->rx_tail -= s->rx_head;
        s->rx_head = 0;
    }
    if (s->rx_tail + len > s->rx_cap) {
        uint32_t ncap = s->rx_cap ? s->rx_cap : 4096;
        uint8_t *nb;
        while (ncap < s->rx_tail + len)
            ncap *= 2;
        if (ncap > UNX_RX_MAX + s->rx_head)
            return -ENOMEM;
        nb = (uint8_t *)realloc(s->rx, ncap);
        if (!nb)
            return -ENOMEM;
        s->rx = nb;
        s->rx_cap = ncap;
    }
    memcpy(s->rx + s->rx_tail, data, len);
    s->rx_tail += len;
    return 0;
}

/* --- создание --- */

int64_t sys_unix_socket(struct process *p, uint64_t type, uint64_t flags)
{
    int t = (int)(type & 0xf);
    struct unix_sock *s;
    struct open_file_desc *ofd;
    int fd;
    if (type != SOCK_STREAM_L && type != SOCK_DGRAM_L &&
        type != SOCK_SEQPACKET_L)
        return -EPROTONOSUPPORT;
    s = sock_new(t);
    if (!s)
        return -ENOMEM;
    ofd = unix_new_ofd(p, s, flags | type);
    if (!ofd) {
        sock_unref(s);
        return -ENOMEM;
    }
    fd = process_fd_install(p, ofd);
    if (fd < 0) {
        free(ofd);
        sock_unref(s);
        return fd;
    }
    return fd;
}

int64_t sys_unix_bind(struct process *p, uint64_t fd, uint64_t addr, uint64_t len)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct unix_sock *s = ofd_unix(ofd);
    char key[UNX_MAX_ADDR];
    int r;
    if (!s)
        return -EBADF;
    if (s->state != US_CREATED)
        return -EINVAL;
    r = parse_unix_addr(p, addr, len, key);
    if (r < 0)
        return r;
    if (registry_find(key))
        return -EADDRINUSE;
    if (key[0] != '@') {
        struct vfs_stat st;
        if (vfs_stat(key, &st) == 0)
            return -EADDRINUSE;
        /* узел сокета в ФС: best effort, реестр - источник правды */
        vfs_mknod(key, 0140777 /* S_IFSOCK|0777 */, 0);
    }
    strncpy(s->addrkey, key, sizeof(s->addrkey) - 1);
    s->next_reg = g_registry;
    g_registry = s;
    s->state = US_BOUND;
    return 0;
}

int64_t sys_unix_listen(struct process *p, uint64_t fd, uint64_t backlog)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct unix_sock *s = ofd_unix(ofd);
    (void)backlog;
    if (!s)
        return -EBADF;
    if (s->type != SOCK_STREAM_L && s->type != SOCK_SEQPACKET_L)
        return -EOPNOTSUPP;
    if (s->state == US_CONNECTED)
        return -EINVAL;
    s->state = US_LISTENING;
    return 0;
}

/* --- пара сокетов --- */

static int unix_pair_install(struct process *p, struct unix_sock *a,
                             struct unix_sock *b, uint64_t type_flags, int fds[2])
{
    struct open_file_desc *o1 = unix_new_ofd(p, a, type_flags);
    struct open_file_desc *o2 = unix_new_ofd(p, b, type_flags);
    if (!o1 || !o2) {
        free(o1);
        free(o2);
        return -ENOMEM;
    }
    fds[0] = process_fd_install(p, o1);
    if (fds[0] < 0) {
        free(o1);
        free(o2);
        return fds[0];
    }
    fds[1] = process_fd_install(p, o2);
    if (fds[1] < 0) {
        process_fd_close(p, fds[0]);
        free(o2);
        return fds[1];
    }
    return 0;
}

int64_t sys_unix_socketpair(struct process *p, uint64_t type, uint64_t sv)
{
    int t = (int)(type & 0xf);
    struct unix_sock *a, *b;
    int fds[2];
    int r;
    if (t != SOCK_STREAM_L && t != SOCK_DGRAM_L && t != SOCK_SEQPACKET_L)
        return -EPROTONOSUPPORT;
    a = sock_new(t);
    b = sock_new(t);
    if (!a || !b) {
        sock_unref(a);
        sock_unref(b);
        return -ENOMEM;
    }
    a->peer = b;
    b->peer = a;
    sock_ref(a);
    sock_ref(b);
    a->state = US_CONNECTED;
    b->state = US_CONNECTED;
    r = unix_pair_install(p, a, b, type, fds);
    sock_unref(a);
    sock_unref(b);
    if (r < 0)
        return r;
    if (sys_copy_to_user(p, (void *)(uintptr_t)sv, fds, sizeof(fds)) != 0) {
        process_fd_close(p, fds[0]);
        process_fd_close(p, fds[1]);
        return -EFAULT;
    }
    return 0;
}

/* --- connect / accept --- */

static int connect_stream(struct unix_sock *s, struct unix_sock *listener)
{
    struct unix_sock *ss;
    if (s->state == US_CONNECTED)
        return -EISCONN;
    if (listener->state != US_LISTENING)
        return -ECONNREFUSED;
    if (listener->accept_count >= UNX_ACCEPT_Q)
        return -EAGAIN;
    ss = sock_new(s->type);
    if (!ss)
        return -ENOMEM;
    ss->state = US_CONNECTED;
    strncpy(ss->addrkey, listener->addrkey, sizeof(ss->addrkey) - 1);
    ss->peer = s;
    s->peer = ss;
    sock_ref(s);
    sock_ref(ss);
    listener->accept_q[(listener->accept_head + listener->accept_count) %
                        UNX_ACCEPT_Q] = ss;
    listener->accept_count++;
    s->state = US_CONNECTED;
    return 0;
}

int64_t sys_unix_connect(struct process *p, uint64_t fd, uint64_t addr,
                         uint64_t len)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct unix_sock *s = ofd_unix(ofd);
    struct unix_sock *target;
    char key[UNX_MAX_ADDR];
    int r;
    if (!s)
        return -EBADF;
    r = parse_unix_addr(p, addr, len, key);
    if (r < 0)
        return r;
    target = registry_find(key);
    if (!target)
        return key[0] == '@' ? -ECONNREFUSED : -ENOENT;
    if (s->type == SOCK_DGRAM_L) {
        if (s->state == US_CONNECTED)
            return -EISCONN;
        if (target->type != SOCK_DGRAM_L)
            return -EPROTOTYPE;
        if (s->state == US_CREATED) {
            /* autobind: нерегистрируемый адрес */
            s->state = US_BOUND;
        }
        s->peer = target;
        sock_ref(target);
        s->state = US_CONNECTED;
        return 0;
    }
    return connect_stream(s, target);
}

int64_t sys_unix_accept(struct process *p, uint64_t fd, uint64_t addr_addr,
                        uint64_t len_addr, uint64_t flags)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct unix_sock *s = ofd_unix(ofd);
    struct unix_sock *ss;
    struct open_file_desc *nofd;
    int nfd;
    if (!s)
        return -EBADF;
    if (s->state != US_LISTENING)
        return -EINVAL;
    for (;;) {
        if (s->accept_count > 0)
            break;
        if (ofd_nonblock(ofd) || (flags & SOCK_NONBLOCK_L))
            return -EAGAIN;
        {
            int r = unix_sleep();
            if (r < 0)
                return r;
        }
    }
    ss = s->accept_q[s->accept_head];
    s->accept_q[s->accept_head] = NULL;
    s->accept_head = (s->accept_head + 1) % UNX_ACCEPT_Q;
    s->accept_count--;
    nofd = unix_new_ofd(p, ss, flags);
    if (!nofd) {
        sock_unref(ss);
        return -ENOMEM;
    }
    nfd = process_fd_install(p, nofd);
    if (nfd < 0) {
        free(nofd);
        sock_unref(ss);
        return nfd;
    }
    if (addr_addr)
        write_unix_addr(p, addr_addr, len_addr, ss->peer ? ss->peer->addrkey : "");
    /* ссылку серверного конца держит OFD; accept_q свою отдала */
    return nfd;
}

/* --- чтение/запись --- */

static void sigpipe_self(struct process *p)
{
    if (!p)
        return;
    signal_send_to_process(p, 13, -1, 0, p->cred.euid, (uint32_t)p->pid);
}

int64_t unix_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count)
{
    struct unix_sock *s = ofd_unix(ofd);
    if (!s)
        return -EBADF;
    if (s->shutdown_rd)
        return 0;
    if (s->type == SOCK_DGRAM_L) {
        struct unix_dgram *d;
        uint32_t n;
        if (!s->dg_head) {
            if (s->peer_closed)
                return 0;
            if (ofd_nonblock(ofd))
                return -EAGAIN;
            for (;;) {
                int r;
                if (s->dg_head)
                    break;
                if (s->peer_closed)
                    return 0;
                r = unix_sleep();
                if (r < 0)
                    return r;
            }
        }
        d = s->dg_head;
        s->dg_head = d->next;
        if (!s->dg_head)
            s->dg_tail = NULL;
        n = d->len < count ? d->len : (uint32_t)count;
        memcpy(buf, d->data, n);
        scm_drop_fds(d->fds, d->nfds); /* plain read(): права не доставляются */
        free(d->data);
        free(d);
        return n;
    }
    /* stream */
    for (;;) {
        uint32_t avail = rx_avail(s);
        if (avail > 0) {
            uint32_t n = avail < count ? avail : (uint32_t)count;
            memcpy(buf, s->rx + s->rx_head, n);
            s->rx_head += n;
            if (s->rx_head == s->rx_tail)
                s->rx_head = s->rx_tail = 0;
            s->rx_read_total += n;
            return n;
        }
        if (s->peer_closed || s->shutdown_wr)
            return 0;
        if (!s->peer)
            return 0;
        if (ofd_nonblock(ofd))
            return -EAGAIN;
        {
            int r = unix_sleep();
            if (r < 0)
                return r;
        }
    }
}

/* Забирает владение fds/nfds (ссылки на OFD): при успехе они уезжают пиру,
 * при любой ошибке - отбрасываются здесь. */
static int push_to_peer_ex(struct process *p, struct unix_sock *s,
                           struct open_file_desc *ofd, const uint8_t *data,
                           uint32_t len, bool block,
                           struct open_file_desc **fds, int nfds)
{
    struct unix_sock *peer = s->peer;
    int r;

    if (!peer || peer->shutdown_rd || peer->peer_closed || s->shutdown_wr) {
        sigpipe_self(p);
        scm_drop_fds(fds, nfds);
        return -EPIPE;
    }
    if (s->type == SOCK_DGRAM_L) {
        struct unix_dgram *d =
            (struct unix_dgram *)calloc(1, sizeof(*d));
        if (!d) {
            scm_drop_fds(fds, nfds);
            return -ENOMEM;
        }
        d->data = (uint8_t *)malloc(len ? len : 1);
        if (!d->data) {
            free(d);
            scm_drop_fds(fds, nfds);
            return -ENOMEM;
        }
        memcpy(d->data, data, len);
        d->len = len;
        d->fds = fds;
        d->nfds = nfds;
        strncpy(d->from, s->addrkey, sizeof(d->from) - 1);
        if (peer->dg_tail)
            peer->dg_tail->next = d;
        else
            peer->dg_head = d;
        peer->dg_tail = d;
        return 0;
    }
    /* stream: блокируемся при переполнении очереди пира */
    for (;;) {
        uint32_t used = rx_avail(peer);
        if (used + len <= UNX_RX_MAX) {
            uint64_t off0 = peer->rx_written;
            r = rx_push(peer, data, len);
            if (r < 0) {
                scm_drop_fds(fds, nfds);
                return r;
            }
            peer->rx_written += len;
            if (nfds > 0) {
                struct scm_rec *rec =
                    (struct scm_rec *)calloc(1, sizeof(*rec));
                if (rec) {
                    rec->off = off0;
                    rec->fds = fds;
                    rec->nfds = nfds;
                    if (peer->scm_tail)
                        peer->scm_tail->next = rec;
                    else
                        peer->scm_head = rec;
                    peer->scm_tail = rec;
                } else {
                    scm_drop_fds(fds, nfds);
                }
            }
            return (int)len;
        }
        if (!block || ofd_nonblock(ofd)) {
            scm_drop_fds(fds, nfds);
            return -EAGAIN;
        }
        {
            int sr = unix_sleep();
            if (sr < 0) {
                scm_drop_fds(fds, nfds);
                return sr;
            }
        }
        peer = s->peer;
        if (!peer || peer->peer_closed) {
            sigpipe_self(p);
            scm_drop_fds(fds, nfds);
            return -EPIPE;
        }
    }
}

static int push_to_peer(struct process *p, struct unix_sock *s,
                        struct open_file_desc *ofd, const uint8_t *data,
                        uint32_t len, bool block)
{
    return push_to_peer_ex(p, s, ofd, data, len, block, NULL, 0);
}

int64_t unix_write_ofd(struct open_file_desc *ofd, const void *buf,
                       uint64_t count)
{
    struct unix_sock *s = ofd_unix(ofd);
    if (!s)
        return -EBADF;
    return push_to_peer(sched_get_current() ? sched_get_current()->process : NULL,
                        s, ofd, (const uint8_t *)buf, (uint32_t)count, true);
}

int64_t sys_unix_sendto(struct process *p, uint64_t fd, uint64_t buf_addr,
                        uint64_t len, uint64_t flags, uint64_t addr,
                        uint64_t addrlen)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct unix_sock *s = ofd_unix(ofd);
    uint8_t stackbuf[8192];
    uint8_t *buf = stackbuf;
    struct unix_sock *saved_peer = NULL;
    int r;
    (void)flags;
    if (!s)
        return -EBADF;
    if (len > sizeof(stackbuf)) {
        buf = (uint8_t *)malloc(len);
        if (!buf)
            return -ENOMEM;
    }
    if (sys_copy_from_user(p, buf, (const void *)(uintptr_t)buf_addr, len) != 0) {
        if (buf != stackbuf)
            free(buf);
        return -EFAULT;
    }
    if (addr) {
        char key[UNX_MAX_ADDR];
        struct unix_sock *target;
        r = parse_unix_addr(p, addr, addrlen, key);
        if (r < 0) {
            if (buf != stackbuf)
                free(buf);
            return r;
        }
        target = registry_find(key);
        if (!target) {
            if (buf != stackbuf)
                free(buf);
            return -ECONNREFUSED;
        }
        saved_peer = s->peer;
        s->peer = target;
        sock_ref(target);
        r = push_to_peer(p, s, ofd, buf, (uint32_t)len, false);
        if (s->peer == target) {
            s->peer = saved_peer;
            sock_unref(target);
        }
    } else {
        if (!s->peer) {
            if (buf != stackbuf)
                free(buf);
            return -ENOTCONN;
        }
        r = push_to_peer(p, s, ofd, buf, (uint32_t)len, false);
    }
    if (buf != stackbuf)
        free(buf);
    return r < 0 ? r : (int64_t)len;
}

int64_t sys_unix_recvfrom(struct process *p, uint64_t fd, uint64_t buf_addr,
                          uint64_t len, uint64_t flags, uint64_t addr_addr,
                          uint64_t addrlen_addr)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct unix_sock *s = ofd_unix(ofd);
    uint8_t *buf;
    bool heap = len > 8192;
    int64_t n;
    struct unix_dgram *d = NULL;
    char from[UNX_MAX_ADDR];
    from[0] = 0;
    if (!s)
        return -EBADF;
    if (s->type == SOCK_DGRAM_L) {
        /* сначала пакет целиком - для корректного from */
        if (!s->dg_head) {
            if (flags & 0x40 /* MSG_DONTWAIT */ || ofd_nonblock(ofd))
                return -EAGAIN;
            for (;;) {
                int r;
                if (s->dg_head)
                    break;
                if (s->peer_closed)
                    return 0;
                r = unix_sleep();
                if (r < 0)
                    return r;
            }
        }
        d = s->dg_head;
        s->dg_head = d->next;
        if (!s->dg_head)
            s->dg_tail = NULL;
        strncpy(from, d->from, sizeof(from) - 1);
        buf = heap ? (uint8_t *)malloc(len) : NULL;
        if (heap && !buf) {
            /* вернуть пакет обратно - грубо, но честно */
            d->next = s->dg_head;
            s->dg_head = d;
            if (!s->dg_tail)
                s->dg_tail = d;
            return -ENOMEM;
        }
        n = d->len < len ? d->len : (int64_t)len;
        if (sys_copy_to_user(p, (void *)(uintptr_t)buf_addr, d->data,
                             (size_t)n) != 0) {
            free(buf);
            free(d->data);
            free(d);
            return -EFAULT;
        }
        free(buf);
        free(d->data);
        free(d);
        if (addr_addr)
            write_unix_addr(p, addr_addr, addrlen_addr, from);
        return n;
    }
    buf = (uint8_t *)malloc(len ? len : 1);
    if (!buf)
        return -ENOMEM;
    n = unix_read_ofd(ofd, buf, len);
    if (n > 0 &&
        sys_copy_to_user(p, (void *)(uintptr_t)buf_addr, buf, (size_t)n) != 0) {
        free(buf);
        return -EFAULT;
    }
    free(buf);
    if (n > 0 && addr_addr)
        write_unix_addr(p, addr_addr, addrlen_addr, s->peer ? s->peer->addrkey : "");
    return n;
}

/* --- готовность для poll/epoll --- */

short unix_poll_ofd(struct open_file_desc *ofd, short want)
{
    struct unix_sock *s = ofd_unix(ofd);
    short rev = 0;
    if (!s)
        return 0x0008; /* POLLERR */
    if (s->state == US_LISTENING && s->accept_count > 0)
        rev |= 0x0001;
    if (s->type == SOCK_DGRAM_L) {
        if (s->dg_head)
            rev |= 0x0001;
    } else if (rx_avail(s) > 0)
        rev |= 0x0001;
    if (s->peer_closed && rx_avail(s) == 0 && s->type != SOCK_DGRAM_L)
        rev |= 0x0010; /* HUP */
    if (s->peer && !s->peer_closed && !s->shutdown_wr &&
        (s->state == US_CONNECTED))
        rev |= 0x0004; /* OUT */
    if (s->state == US_CREATED)
        rev |= 0x0004;
    (void)want;
    return rev;
}

/* shutdown(fd, how): 0=RD,1=WR,2=RDWR */
int64_t sys_unix_shutdown(struct process *p, uint64_t fd, uint64_t how)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct unix_sock *s = ofd_unix(ofd);
    (void)p;
    if (!s)
        return -EBADF;
    if (how & 1)
        s->shutdown_rd = true;
    if (how & 2) {
        s->shutdown_wr = true;
        if (s->peer)
            s->peer->peer_closed = true;
    }
    return 0;
}

/* getsockname/getpeername для AF_UNIX */
int64_t sys_unix_getsockname(struct process *p, uint64_t fd, uint64_t addr_addr,
                             uint64_t len_addr, bool peer)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct unix_sock *s = ofd_unix(ofd);
    const char *key;
    if (!s)
        return -EBADF;
    key = peer ? (s->peer ? s->peer->addrkey : "") : s->addrkey;
    return write_unix_addr(p, addr_addr, len_addr, key);
}

/* Внутренние буферные API для sendmsg/recvmsg (sys_linux.c). */

/* Забирает владение fds (даже при ошибке - отбрасывает сам). */
int64_t unix_sendto_buf_scm(struct process *p, struct open_file_desc *ofd,
                            const void *kbuf, uint64_t len, uint64_t addr,
                            uint64_t addrlen, struct open_file_desc **fds,
                            int nfds)
{
    struct unix_sock *s = ofd_unix(ofd);
    struct unix_sock *saved_peer = NULL;
    int r;
    if (!s) {
        scm_drop_fds(fds, nfds);
        return -EBADF;
    }
    if (addr) {
        char key[UNX_MAX_ADDR];
        struct unix_sock *target;
        r = parse_unix_addr(p, addr, addrlen, key);
        if (r < 0) {
            scm_drop_fds(fds, nfds);
            return r;
        }
        target = registry_find(key);
        if (!target) {
            scm_drop_fds(fds, nfds);
            return -ECONNREFUSED;
        }
        saved_peer = s->peer;
        s->peer = target;
        sock_ref(target);
        r = push_to_peer_ex(p, s, ofd, (const uint8_t *)kbuf, (uint32_t)len,
                            false, fds, nfds);
        if (s->peer == target) {
            s->peer = saved_peer;
            sock_unref(target);
        }
    } else {
        if (!s->peer) {
            scm_drop_fds(fds, nfds);
            return -ENOTCONN;
        }
        r = push_to_peer_ex(p, s, ofd, (const uint8_t *)kbuf, (uint32_t)len,
                            false, fds, nfds);
    }
    return r < 0 ? r : (int64_t)len;
}

int64_t unix_sendto_buf(struct process *p, struct open_file_desc *ofd,
                        const void *kbuf, uint64_t len, uint64_t addr,
                        uint64_t addrlen)
{
    return unix_sendto_buf_scm(p, ofd, kbuf, len, addr, addrlen, NULL, 0);
}

/* out_fds/out_nfds могут быть NULL: тогда принятые права отбрасываются
 * (как обычный recv). При non-NULL владение OFD переходит вызывающему. */
int64_t unix_recv_buf_scm(struct process *p, struct open_file_desc *ofd,
                          void *kbuf, uint64_t len, uint64_t flags,
                          char from_out[108],
                          struct open_file_desc ***out_fds, int *out_nfds)
{
    struct unix_sock *s = ofd_unix(ofd);
    (void)p;
    if (from_out)
        from_out[0] = 0;
    if (out_fds)
        *out_fds = NULL;
    if (out_nfds)
        *out_nfds = 0;
    if (!s)
        return -EBADF;
    if (s->type != SOCK_DGRAM_L) {
        uint64_t read_before = s->rx_read_total;
        int64_t n;
        /* Права без байт (sendmsg с пустым iov): отдаём не блокируясь. */
        if (rx_avail(s) == 0 && s->scm_head &&
            s->scm_head->off <= s->rx_read_total) {
            struct scm_rec *rec = s->scm_head;
            s->scm_head = rec->next;
            if (!s->scm_head)
                s->scm_tail = NULL;
            if (out_fds) {
                *out_fds = rec->fds;
                if (out_nfds)
                    *out_nfds = rec->nfds;
            } else {
                scm_drop_fds(rec->fds, rec->nfds);
            }
            free(rec);
            return 0;
        }
        n = unix_read_ofd(ofd, kbuf, len);
        if (n > 0 && s->scm_head &&
            s->scm_head->off < read_before + (uint64_t)n) {
            struct scm_rec *rec = s->scm_head;
            s->scm_head = rec->next;
            if (!s->scm_head)
                s->scm_tail = NULL;
            if (out_fds) {
                *out_fds = rec->fds;
                if (out_nfds)
                    *out_nfds = rec->nfds;
            } else {
                scm_drop_fds(rec->fds, rec->nfds);
            }
            free(rec);
        }
        return n;
    }
    if (!s->dg_head) {
        if ((flags & 0x40) || ofd_nonblock(ofd))
            return -EAGAIN;
        for (;;) {
            int r;
            if (s->dg_head)
                break;
            if (s->peer_closed)
                return 0;
            r = unix_sleep();
            if (r < 0)
                return r;
        }
    }
    {
        struct unix_dgram *d = s->dg_head;
        uint32_t n = d->len < len ? d->len : (uint32_t)len;
        s->dg_head = d->next;
        if (!s->dg_head)
            s->dg_tail = NULL;
        memcpy(kbuf, d->data, n);
        if (from_out)
            strncpy(from_out, d->from, 107);
        if (out_fds) {
            *out_fds = d->fds;
            if (out_nfds)
                *out_nfds = d->nfds;
        } else {
            scm_drop_fds(d->fds, d->nfds);
        }
        free(d->data);
        free(d);
        return n;
    }
}

int64_t unix_recv_buf(struct process *p, struct open_file_desc *ofd, void *kbuf,
                      uint64_t len, uint64_t flags, char from_out[108])
{
    return unix_recv_buf_scm(p, ofd, kbuf, len, flags, from_out, NULL, NULL);
}
