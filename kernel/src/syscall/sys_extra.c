/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - Linux ABI, уровень lx (часть 1): семейство *at,
 * statx, timerfd/eventfd/signalfd/inotify/pidfd OFD-объекты, flock,
 * mincore/mlock-заглушки успеха. Объекты событий живут здесь же;
 * extra_ofd_release вызывается из process_ofd_release.
 */
#include <syscall/syscall.h>
#include <process/process.h>
#include <scheduler/scheduler.h>
#include <fs/vfs.h>
#include <mm/malloc.h>
#include <services/globaltimeservice.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

extern void unix_sock_release(void *obj);
extern void iouring_obj_release(void *obj);

#define AT_FDCWD_L (-100)
#define AT_EMPTY_PATH_L 0x1000
#define AT_SYMLINK_NOFOLLOW_L 0x100
#define AT_EACCESS_L 0x200

#define O_NONBLOCK_X 04000
#define O_CLOEXEC_X 02000000

/* ---------- общие помощники ---------- */

static struct open_file_desc *new_ofd_x(int kind)
{
    struct open_file_desc *ofd =
        (struct open_file_desc *)calloc(1, sizeof(*ofd));
    if (!ofd)
        return NULL;
    ofd->kind = kind;
    ofd->vfd = -1;
    ofd->lwip_sock = -1;
    ofd->refcount = 1;
    return ofd;
}

static int install_ofd(struct process *p, struct open_file_desc *ofd)
{
    int fd = process_fd_install(p, ofd);
    if (fd < 0)
        process_ofd_release(ofd);
    return fd;
}

/* Нормализация абсолютного пути: схлопнуть "//", "/./", "/../" текстом. */
static void normalize_path(char *path)
{
    char tmp[512];
    char *parts[64];
    int n = 0;
    char *cur;
    size_t len = strlen(path);
    if (len >= sizeof(tmp))
        len = sizeof(tmp) - 1;
    memcpy(tmp, path, len);
    tmp[len] = 0;
    cur = tmp;
    while (*cur && n < 64) {
        char *tok;
        while (*cur == '/')
            cur++;
        if (!*cur)
            break;
        tok = cur;
        while (*cur && *cur != '/')
            cur++;
        if (*cur) {
            *cur = 0;
            cur++;
        }
        if (!strcmp(tok, "."))
            continue;
        if (!strcmp(tok, "..")) {
            if (n > 0)
                n--;
            continue;
        }
        parts[n++] = tok;
    }
    path[0] = 0;
    if (n == 0) {
        strcpy(path, "/");
        return;
    }
    for (int i = 0; i < n; i++) {
        strcat(path, "/");
        strcat(path, parts[i]);
    }
}

/* Резолв пути относительно dirfd в абсолютный. Пустой путь при
   AT_EMPTY_PATH берёт путь самого dirfd. */
static int resolve_at(struct process *p, uint64_t dirfd, const char *rel,
                      uint64_t at_flags, char *out, size_t cap)
{
    out[0] = 0;
    if (!rel || !rel[0]) {
        if ((at_flags & AT_EMPTY_PATH_L) && (int64_t)dirfd != AT_FDCWD_L) {
            struct open_file_desc *ofd = process_fd_get(p, (int)dirfd);
            if (!ofd)
                return -EBADF;
            if (!ofd->path[0])
                return -ENOENT;
            strncpy(out, ofd->path, cap - 1);
            return 0;
        }
        return -ENOENT;
    }
    if (rel[0] == '/') {
        strncpy(out, rel, cap - 1);
        normalize_path(out);
        return 0;
    }
    if ((int64_t)dirfd == AT_FDCWD_L)
        return sys_make_absolute(p, rel, out, cap);
    {
        struct open_file_desc *ofd = process_fd_get(p, (int)dirfd);
        if (!ofd)
            return -EBADF;
        if (!ofd->path[0])
            return -ENOTDIR;
        snprintf(out, cap, "%s/%s", ofd->path, rel);
        normalize_path(out);
        return 0;
    }
}

static int64_t realtime_now_sec(void)
{
    int64_t s = time_get_realtime_epoch_sec();
    if (s > 0)
        return s;
    return (int64_t)(sched_get_time_ns() / 1000000000ull);
}

static uint64_t realtime_now_ns(void)
{
    int64_t ms = time_get_realtime_epoch_ms();
    if (ms > 0)
        return (uint64_t)ms * 1000000ull;
    return sched_get_time_ns();
}

uint64_t sys_realtime_ns(void)
{
    return realtime_now_ns();
}

/* ---------- read/write ядра по OFD (для sendfile/splice/...) ---------- */

int64_t ofd_read_kernel(struct process *p, struct open_file_desc *ofd,
                        void *kbuf, uint64_t count, int64_t pos_override)
{
    (void)p;
    switch (ofd->kind) {
    case OFD_KIND_VFS: {
        int64_t saved = -1;
        int64_t r;
        if (pos_override >= 0) {
            saved = (int64_t)vfs_lseek(ofd->vfd, 0, SEEK_CUR);
            if (vfs_lseek(ofd->vfd, pos_override, SEEK_SET) < 0)
                return -ESPIPE;
        }
        r = (int64_t)vfs_read(ofd->vfd, kbuf, count);
        if (saved >= 0)
            vfs_lseek(ofd->vfd, saved, SEEK_SET);
        return r;
    }
    case OFD_KIND_MEMFD: {
        uint64_t off = pos_override >= 0 ? (uint64_t)pos_override : ofd->pos;
        int64_t n = memfd_pread_obj((struct memfd_obj *)ofd->obj, kbuf, count, off);
        if (n > 0 && pos_override < 0)
            ofd->pos += (uint64_t)n;
        return n;
    }
    case OFD_KIND_PIPE:
        return pipe_read_ofd(ofd, kbuf, count, (ofd->flags & O_NONBLOCK_X) != 0);
    case OFD_KIND_SOCKET:
        return sock_read_ofd(ofd, kbuf, count);
    case OFD_KIND_UNXSOCK:
        return unix_read_ofd(ofd, kbuf, count);
    default:
        return -EINVAL;
    }
}

int64_t ofd_write_kernel(struct process *p, struct open_file_desc *ofd,
                         const void *kbuf, uint64_t count, int64_t pos_override)
{
    switch (ofd->kind) {
    case OFD_KIND_VFS: {
        int64_t saved = -1;
        int64_t r;
        if (pos_override >= 0) {
            saved = (int64_t)vfs_lseek(ofd->vfd, 0, SEEK_CUR);
            if (vfs_lseek(ofd->vfd, pos_override, SEEK_SET) < 0)
                return -ESPIPE;
        }
        r = (int64_t)vfs_write(ofd->vfd, kbuf, count);
        if (saved >= 0)
            vfs_lseek(ofd->vfd, saved, SEEK_SET);
        if (r > 0 && ofd->path[0])
            inotify_notify_path(ofd->path, 0x2 /* IN_MODIFY */);
        return r;
    }
    case OFD_KIND_MEMFD: {
        uint64_t off = pos_override >= 0 ? (uint64_t)pos_override : ofd->pos;
        int64_t n = memfd_pwrite_obj((struct memfd_obj *)ofd->obj, kbuf, count, off);
        if (n > 0 && pos_override < 0)
            ofd->pos += (uint64_t)n;
        return n;
    }
    case OFD_KIND_PIPE:
        return pipe_write_ofd(ofd, kbuf, count, (ofd->flags & O_NONBLOCK_X) != 0);
    case OFD_KIND_SOCKET:
        return sock_write_ofd(ofd, kbuf, count);
    case OFD_KIND_UNXSOCK:
        return unix_write_ofd(ofd, kbuf, count);
    default:
        return -EINVAL;
    }
    (void)p;
}

/* ---------- timerfd ---------- */

struct timerfd_obj {
    int clockid;
    bool armed;
    uint64_t next_mono_ns;   /* дедлайн по sched_get_time_ns */
    uint64_t interval_ns;
    uint64_t expirations;    /* накопитель до следующего read */
};

static uint64_t clock_now_ns(int clockid)
{
    if (clockid == 0 /* CLOCK_REALTIME */)
        return realtime_now_ns();
    return sched_get_time_ns();
}

static void timerfd_update(struct timerfd_obj *o)
{
    uint64_t now;
    if (!o->armed)
        return;
    now = sched_get_time_ns();
    if (now < o->next_mono_ns)
        return;
    if (o->interval_ns == 0) {
        o->expirations += 1;
        o->armed = false;
        return;
    }
    {
        uint64_t elapsed = now - o->next_mono_ns;
        uint64_t n = 1 + elapsed / o->interval_ns;
        o->expirations += n;
        o->next_mono_ns += n * o->interval_ns;
    }
}

int64_t sys_timerfd_create(struct process *p, uint64_t clockid, uint64_t flags)
{
    struct timerfd_obj *o;
    struct open_file_desc *ofd;
    if (clockid != 0 && clockid != 1)
        return -EINVAL;
    o = (struct timerfd_obj *)calloc(1, sizeof(*o));
    if (!o)
        return -ENOMEM;
    o->clockid = (int)clockid;
    ofd = new_ofd_x(OFD_KIND_TIMERFD);
    if (!ofd) {
        free(o);
        return -ENOMEM;
    }
    ofd->obj = o;
    if (flags & O_NONBLOCK_X)
        ofd->flags |= O_NONBLOCK_X;
    if (flags & O_CLOEXEC_X)
        ofd->flags |= OFD_CLOEXEC;
    return install_ofd(p, ofd);
}

int64_t sys_timerfd_settime(struct process *p, uint64_t fd, uint64_t flags,
                            uint64_t new_addr, uint64_t old_addr)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct timerfd_obj *o;
    int64_t nv[4]; /* interval sec,nsec; value sec,nsec */
    int64_t oldv[4] = {0, 0, 0, 0};
    uint64_t now_mono = sched_get_time_ns();
    uint64_t val_ns, int_ns, deadline_mono;
    if (!ofd || ofd->kind != OFD_KIND_TIMERFD)
        return -EBADF;
    o = (struct timerfd_obj *)ofd->obj;
    if (sys_copy_from_user(p, nv, (const void *)(uintptr_t)new_addr, 32) != 0)
        return -EFAULT;
    timerfd_update(o);
    if (o->armed) {
        uint64_t remain = o->next_mono_ns > now_mono ? o->next_mono_ns - now_mono : 0;
        oldv[0] = (int64_t)(o->interval_ns / 1000000000ull);
        oldv[1] = (int64_t)(o->interval_ns % 1000000000ull);
        oldv[2] = (int64_t)(remain / 1000000000ull);
        oldv[3] = (int64_t)(remain % 1000000000ull);
    }
    if (old_addr) {
        int r = sys_copy_to_user(p, (void *)(uintptr_t)old_addr, oldv, 32);
        if (r != 0)
            return r;
    }
    int_ns = (uint64_t)nv[0] * 1000000000ull + (uint64_t)nv[1];
    val_ns = (uint64_t)nv[2] * 1000000000ull + (uint64_t)nv[3];
    o->interval_ns = int_ns;
    o->expirations = 0;
    if (val_ns == 0) {
        o->armed = false;
        return 0;
    }
    if (flags & 1 /* TFD_TIMER_ABSTIME */) {
        /* абсолютное время в часах clockid -> моно-дедлайн */
        uint64_t clock_now = clock_now_ns(o->clockid);
        uint64_t remain = val_ns > clock_now ? val_ns - clock_now : 0;
        deadline_mono = now_mono + remain;
    } else {
        deadline_mono = now_mono + val_ns;
    }
    o->next_mono_ns = deadline_mono;
    o->armed = true;
    return 0;
}

int64_t sys_timerfd_gettime(struct process *p, uint64_t fd, uint64_t buf)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct timerfd_obj *o;
    int64_t out[4] = {0, 0, 0, 0};
    uint64_t now_mono = sched_get_time_ns();
    if (!ofd || ofd->kind != OFD_KIND_TIMERFD)
        return -EBADF;
    o = (struct timerfd_obj *)ofd->obj;
    timerfd_update(o);
    out[0] = (int64_t)(o->interval_ns / 1000000000ull);
    out[1] = (int64_t)(o->interval_ns % 1000000000ull);
    if (o->armed) {
        uint64_t remain = o->next_mono_ns > now_mono ? o->next_mono_ns - now_mono : 0;
        out[2] = (int64_t)(remain / 1000000000ull);
        out[3] = (int64_t)(remain % 1000000000ull);
    }
    return sys_copy_to_user(p, (void *)(uintptr_t)buf, out, 32);
}

int64_t timerfd_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count)
{
    struct timerfd_obj *o = (struct timerfd_obj *)ofd->obj;
    if (!o)
        return -EINVAL;
    if (count < 8)
        return -EINVAL;
    for (;;) {
        timerfd_update(o);
        if (o->expirations > 0) {
            uint64_t e = o->expirations;
            o->expirations = 0;
            memcpy(buf, &e, 8);
            return 8;
        }
        if (ofd->flags & O_NONBLOCK_X)
            return -EAGAIN;
        if (signal_interruptible(sched_get_current()))
            return -EINTR;
        sched_sleep_ms(5);
    }
}

short timerfd_poll_ofd(struct open_file_desc *ofd)
{
    struct timerfd_obj *o = (struct timerfd_obj *)ofd->obj;
    if (!o)
        return 0x0008;
    timerfd_update(o);
    return o->expirations > 0 ? 0x0001 : 0;
}

/* ---------- eventfd ---------- */

struct eventfd_obj {
    uint64_t counter;
    bool sem;
};

int64_t sys_eventfd2(struct process *p, uint64_t initval, uint64_t flags)
{
    struct eventfd_obj *o;
    struct open_file_desc *ofd;
    if (initval > 0xFFFFFFFFFFFFFFFEull)
        return -EINVAL;
    o = (struct eventfd_obj *)calloc(1, sizeof(*o));
    if (!o)
        return -ENOMEM;
    o->counter = initval;
    o->sem = (flags & 0x1 /* EFD_SEMAPHORE */) != 0;
    ofd = new_ofd_x(OFD_KIND_EVENTFD);
    if (!ofd) {
        free(o);
        return -ENOMEM;
    }
    ofd->obj = o;
    if (flags & O_NONBLOCK_X)
        ofd->flags |= O_NONBLOCK_X;
    if (flags & O_CLOEXEC_X)
        ofd->flags |= OFD_CLOEXEC;
    return install_ofd(p, ofd);
}

int64_t eventfd_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count)
{
    struct eventfd_obj *o = (struct eventfd_obj *)ofd->obj;
    uint64_t v;
    if (!o)
        return -EINVAL;
    if (count < 8)
        return -EINVAL;
    for (;;) {
        if (o->counter > 0) {
            if (o->sem) {
                v = 1;
                o->counter -= 1;
            } else {
                v = o->counter;
                o->counter = 0;
            }
            memcpy(buf, &v, 8);
            return 8;
        }
        if (ofd->flags & O_NONBLOCK_X)
            return -EAGAIN;
        if (signal_interruptible(sched_get_current()))
            return -EINTR;
        sched_sleep_ms(5);
    }
}

int64_t eventfd_write_ofd(struct open_file_desc *ofd, const void *buf,
                          uint64_t count)
{
    struct eventfd_obj *o = (struct eventfd_obj *)ofd->obj;
    uint64_t v;
    if (!o)
        return -EINVAL;
    if (count < 8)
        return -EINVAL;
    memcpy(&v, buf, 8);
    if (v == 0xFFFFFFFFFFFFFFFFull)
        return -EINVAL;
    if (o->counter + v < o->counter ||
        o->counter + v > 0xFFFFFFFFFFFFFFFEull)
        return -EAGAIN;
    o->counter += v;
    return 8;
}

short eventfd_poll_ofd(struct open_file_desc *ofd)
{
    struct eventfd_obj *o = (struct eventfd_obj *)ofd->obj;
    short rev = 0x0004; /* POLLOUT почти всегда */
    if (!o)
        return 0x0008;
    if (o->counter > 0)
        rev |= 0x0001;
    return rev;
}

/* ---------- signalfd ---------- */

struct signalfd_obj {
    uint64_t mask;
};

int64_t sys_signalfd4(struct process *p, uint64_t fd, uint64_t mask_addr,
                      uint64_t sizemask, uint64_t flags)
{
    uint8_t kbuf[128];
    uint64_t mask = 0;
    struct open_file_desc *ofd;
    struct signalfd_obj *o;
    uint64_t take;
    if (sizemask < 8)
        return -EINVAL;
    take = sizemask < sizeof(kbuf) ? sizemask : sizeof(kbuf);
    memset(kbuf, 0, sizeof(kbuf));
    if (sys_copy_from_user(p, kbuf, (const void *)(uintptr_t)mask_addr, take) != 0)
        return -EFAULT;
    memcpy(&mask, kbuf, 8);
    if ((int64_t)fd >= 0) {
        ofd = process_fd_get(p, (int)fd);
        if (!ofd || ofd->kind != OFD_KIND_SIGNALFD)
            return -EBADF;
        o = (struct signalfd_obj *)ofd->obj;
        o->mask = mask;
        return (int64_t)fd;
    }
    o = (struct signalfd_obj *)calloc(1, sizeof(*o));
    if (!o)
        return -ENOMEM;
    o->mask = mask;
    ofd = new_ofd_x(OFD_KIND_SIGNALFD);
    if (!ofd) {
        free(o);
        return -ENOMEM;
    }
    ofd->obj = o;
    if (flags & O_NONBLOCK_X)
        ofd->flags |= O_NONBLOCK_X;
    if (flags & O_CLOEXEC_X)
        ofd->flags |= OFD_CLOEXEC;
    return install_ofd(p, ofd);
}

int64_t signalfd_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count)
{
    struct signalfd_obj *o = (struct signalfd_obj *)ofd->obj;
    struct process *p = sched_get_current() ? sched_get_current()->process : NULL;
    uint8_t info[128];
    if (!o || !p)
        return -EINVAL;
    if (count < 128)
        return -EINVAL;
    for (;;) {
        uint64_t cand = p->sig_pending & o->mask;
        if (cand) {
            int signo = 1;
            while (signo <= 64 && !(cand & (1ull << (signo - 1))))
                signo++;
            if (signo > 64)
                return -EIO;
            p->sig_pending &= ~(1ull << (signo - 1));
            memset(info, 0, sizeof(info));
            *(uint32_t *)(info + 0) = (uint32_t)signo;
            *(int32_t *)(info + 8) = p->sigq[signo].code;
            if (p->sigq[signo].code >= 0) {
                *(uint64_t *)(info + 48) = p->sigq[signo].value;
            } else {
                *(uint32_t *)(info + 12) = p->sigq[signo].pid;
                *(uint32_t *)(info + 16) = p->sigq[signo].uid;
            }
            memcpy(buf, info, 128);
            return 128;
        }
        if (ofd->flags & O_NONBLOCK_X)
            return -EAGAIN;
        if (signal_interruptible(sched_get_current()))
            return -EINTR;
        sched_sleep_ms(5);
    }
}

short signalfd_poll_ofd(struct open_file_desc *ofd)
{
    struct signalfd_obj *o = (struct signalfd_obj *)ofd->obj;
    struct process *p = sched_get_current() ? sched_get_current()->process : NULL;
    if (!o || !p)
        return 0x0008;
    return (p->sig_pending & o->mask) ? 0x0001 : 0;
}

/* ---------- inotify ---------- */

#define IN_ACCESS_L 0x1
#define IN_MODIFY_L 0x2
#define IN_ATTRIB_L 0x4
#define IN_CLOSE_WRITE_L 0x8
#define IN_MOVED_FROM_L 0x40
#define IN_MOVED_TO_L 0x80
#define IN_CREATE_L 0x100
#define IN_DELETE_L 0x200
#define IN_DELETE_SELF_L 0x400
#define IN_MOVE_SELF_L 0x800
#define IN_UNMOUNT_L 0x2000
#define IN_Q_OVERFLOW_L 0x4000
#define IN_IGNORED_L 0x8000
#define IN_ISDIR_L 0x40000000u
#define IN_ONESHOT_L 0x80000000u

struct ino_watch {
    int wd;
    char path[512];
    uint32_t mask;
    struct ino_watch *next;
};

struct ino_event {
    int wd;
    uint32_t mask;
    uint32_t cookie;
    char name[256];
    struct ino_event *next;
};

struct inotify_obj {
    struct ino_watch *watches;
    struct ino_event *head, *tail;
    int next_wd;
};

static struct inotify_obj *g_inotify_all[64];
static int g_inotify_n;

static void inotify_queue(struct inotify_obj *o, int wd, uint32_t mask,
                          const char *name)
{
    struct ino_event *e = (struct ino_event *)calloc(1, sizeof(*e));
    if (!e)
        return;
    e->wd = wd;
    e->mask = mask;
    if (name)
        strncpy(e->name, name, sizeof(e->name) - 1);
    if (o->tail)
        o->tail->next = e;
    else
        o->head = e;
    o->tail = e;
}

void inotify_notify_path(const char *abspath, uint32_t mask)
{
    char dir[512];
    const char *base = abspath;
    const char *slash = strrchr(abspath, '/');
    size_t dlen;
    if (!abspath || !abspath[0])
        return;
    if (slash && slash != abspath) {
        dlen = (size_t)(slash - abspath);
        if (dlen >= sizeof(dir))
            dlen = sizeof(dir) - 1;
        memcpy(dir, abspath, dlen);
        dir[dlen] = 0;
        base = slash + 1;
    } else {
        strcpy(dir, "/");
        if (slash)
            base = slash + 1;
    }
    for (int i = 0; i < g_inotify_n; i++) {
        struct inotify_obj *o = g_inotify_all[i];
        for (struct ino_watch *w = o->watches; w; w = w->next) {
            if (!strcmp(w->path, abspath)) {
                uint32_t ev = mask;
                if (ev & IN_CREATE_L) {
                    struct vfs_stat st;
                    if (vfs_stat(abspath, &st) == 0 && (st.mode & 0170000) == 0040000)
                        ev |= IN_ISDIR_L;
                }
                if (w->mask & ev)
                    inotify_queue(o, w->wd, ev, "");
                if (ev & IN_DELETE_SELF_L)
                    inotify_queue(o, w->wd, IN_IGNORED_L, "");
            } else if (!strcmp(w->path, dir)) {
                uint32_t ev = mask;
                if (ev & IN_CREATE_L) {
                    struct vfs_stat st;
                    if (vfs_stat(abspath, &st) == 0 && (st.mode & 0170000) == 0040000)
                        ev |= IN_ISDIR_L;
                }
                if (w->mask & ev)
                    inotify_queue(o, w->wd, ev, base);
            }
        }
    }
}

int64_t sys_inotify_init1(struct process *p, uint64_t flags)
{
    struct inotify_obj *o = (struct inotify_obj *)calloc(1, sizeof(*o));
    struct open_file_desc *ofd;
    if (!o)
        return -ENOMEM;
    o->next_wd = 1;
    ofd = new_ofd_x(OFD_KIND_INOTIFY);
    if (!ofd) {
        free(o);
        return -ENOMEM;
    }
    ofd->obj = o;
    if (flags & O_NONBLOCK_X)
        ofd->flags |= O_NONBLOCK_X;
    if (flags & O_CLOEXEC_X)
        ofd->flags |= OFD_CLOEXEC;
    if (g_inotify_n < 64)
        g_inotify_all[g_inotify_n++] = o;
    return install_ofd(p, ofd);
}

int64_t sys_inotify_add_watch(struct process *p, uint64_t fd, uint64_t path_addr,
                              uint64_t mask)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct inotify_obj *o;
    char upath[256];
    char apath[512];
    struct vfs_stat st;
    int r;
    if (!ofd || ofd->kind != OFD_KIND_INOTIFY)
        return -EBADF;
    o = (struct inotify_obj *)ofd->obj;
    r = sys_strncpy_from_user(p, upath, (const void *)(uintptr_t)path_addr,
                              sizeof(upath));
    if (r < 0)
        return r;
    r = sys_make_absolute(p, upath, apath, sizeof(apath));
    if (r < 0)
        return r;
    normalize_path(apath);
    if (vfs_stat(apath, &st) != 0)
        return -ENOENT;
    for (struct ino_watch *w = o->watches; w; w = w->next) {
        if (!strcmp(w->path, apath)) {
            w->mask = (uint32_t)mask;
            return w->wd;
        }
    }
    {
        struct ino_watch *w = (struct ino_watch *)calloc(1, sizeof(*w));
        if (!w)
            return -ENOMEM;
        w->wd = o->next_wd++;
        strncpy(w->path, apath, sizeof(w->path) - 1);
        w->mask = (uint32_t)mask;
        w->next = o->watches;
        o->watches = w;
        return w->wd;
    }
}

int64_t sys_inotify_rm_watch(struct process *p, uint64_t fd, uint64_t wd)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct inotify_obj *o;
    (void)p;
    if (!ofd || ofd->kind != OFD_KIND_INOTIFY)
        return -EBADF;
    o = (struct inotify_obj *)ofd->obj;
    {
        struct ino_watch **pp = &o->watches;
        while (*pp) {
            if ((*pp)->wd == (int)wd) {
                struct ino_watch *dead = *pp;
                *pp = dead->next;
                free(dead);
                inotify_queue(o, (int)wd, IN_IGNORED_L, "");
                return 0;
            }
            pp = &(*pp)->next;
        }
    }
    return -EINVAL;
}

int64_t inotify_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count)
{
    struct inotify_obj *o = (struct inotify_obj *)ofd->obj;
    uint64_t done = 0;
    if (!o)
        return -EINVAL;
    for (;;) {
        struct ino_event *e = o->head;
        uint32_t nl = 0;
        uint32_t recsz;
        if (!e) {
            if (done > 0)
                return (int64_t)done;
            if (ofd->flags & O_NONBLOCK_X)
                return -EAGAIN;
            if (signal_interruptible(sched_get_current()))
                return -EINTR;
            sched_sleep_ms(5);
            continue;
        }
        if (e->name[0])
            nl = (uint32_t)((strlen(e->name) + 1 + 3) & ~3u);
        recsz = 16 + nl;
        if (done == 0 && recsz > count)
            return -EINVAL;
        if (done + recsz > count)
            return (int64_t)done;
        {
            uint8_t hdr[16];
            int32_t wd = e->wd;
            memcpy(hdr + 0, &wd, 4);
            memcpy(hdr + 4, &e->mask, 4);
            memcpy(hdr + 8, &e->cookie, 4);
            memcpy(hdr + 12, &nl, 4);
            memcpy((uint8_t *)buf + done, hdr, 16);
            if (nl) {
                memset((uint8_t *)buf + done + 16, 0, nl);
                memcpy((uint8_t *)buf + done + 16, e->name, strlen(e->name));
            }
        }
        done += recsz;
        o->head = e->next;
        if (!o->head)
            o->tail = NULL;
        free(e);
    }
}

short inotify_poll_ofd(struct open_file_desc *ofd)
{
    struct inotify_obj *o = (struct inotify_obj *)ofd->obj;
    if (!o)
        return 0x0008;
    return o->head ? 0x0001 : 0;
}

/* ---------- pidfd ---------- */

int64_t sys_pidfd_open(struct process *p, uint64_t pid, uint64_t flags)
{
    struct open_file_desc *ofd;
    struct process *target;
    (void)p;
    if (flags != 0)
        return -EINVAL;
    target = process_by_pid(pid);
    if (!target) {
        thread_t *t = sched_get_by_tid(pid);
        target = t ? t->process : NULL;
        if (!target)
            return -ESRCH;
    }
    ofd = new_ofd_x(OFD_KIND_PIDFD);
    if (!ofd)
        return -ENOMEM;
    ofd->obj = (void *)(uintptr_t)target->pid;
    ofd->flags |= OFD_CLOEXEC;
    return install_ofd(p, ofd);
}

short pidfd_poll_ofd(struct open_file_desc *ofd)
{
    uint64_t pid = (uint64_t)(uintptr_t)ofd->obj;
    struct process *t = process_by_pid(pid);
    if (!t)
        return 0x0001; /* процесс ушёл: pidfd всегда готов */
    return t->exited ? 0x0001 : 0;
}

int64_t sys_pidfd_send_signal(struct process *p, uint64_t fd, uint64_t signo,
                              uint64_t info_addr, uint64_t flags)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    uint64_t pid;
    int si_code = -1;
    uint64_t si_value = 0;
    if (!ofd || ofd->kind != OFD_KIND_PIDFD)
        return -EBADF;
    if (flags != 0)
        return -EINVAL;
    pid = (uint64_t)(uintptr_t)ofd->obj;
    if (info_addr) {
        uint8_t info[128];
        if (sys_copy_from_user(p, info, (const void *)(uintptr_t)info_addr, 128) != 0)
            return -EFAULT;
        si_code = *(int32_t *)(info + 8);
        si_value = *(uint64_t *)(info + 16);
        if (si_code < 0)
            return -EINVAL;
    }
    return sys_kill_pid(p, sched_get_current(), pid, signo, si_code, si_value);
}

/* ---------- flock ---------- */

struct flock_entry {
    char key[512];
    uint32_t mode; /* 1 SH, 2 EX */
    struct open_file_desc *holder;
    struct flock_entry *next;
};

static struct flock_entry *g_flocks;

static void flock_key(struct open_file_desc *ofd, char *out, size_t cap)
{
    if (ofd->path[0])
        snprintf(out, cap, "P:%s", ofd->path);
    else
        snprintf(out, cap, "O:%p", (void *)ofd);
}

int64_t sys_flock(struct process *p, uint64_t fd, uint64_t op)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    char key[512];
    bool nonblock = (op & 4) != 0;
    uint32_t want = 0;
    struct flock_entry *mine = NULL;
    if (!ofd || ofd->kind != OFD_KIND_VFS)
        return -EBADF;
    flock_key(ofd, key, sizeof(key));
    if ((op & 0xff) == 8 /* LOCK_UN */) {
        struct flock_entry **pp = &g_flocks;
        while (*pp) {
            if ((*pp)->holder == ofd && !strcmp((*pp)->key, key)) {
                struct flock_entry *dead = *pp;
                *pp = dead->next;
                free(dead);
                break;
            }
            pp = &(*pp)->next;
        }
        return 0;
    }
    if ((op & 0xff) == 1)
        want = 1;
    else if ((op & 0xff) == 2)
        want = 2;
    else
        return -EINVAL;
    for (;;) {
        bool conflict = false;
        mine = NULL;
        for (struct flock_entry *e = g_flocks; e; e = e->next) {
            if (!strcmp(e->key, key)) {
                if (e->holder == ofd) {
                    mine = e;
                    continue;
                }
                if (want == 2 || e->mode == 2)
                    conflict = true;
            }
        }
        if (!conflict) {
            if (!mine) {
                mine = (struct flock_entry *)calloc(1, sizeof(*mine));
                if (!mine)
                    return -ENOMEM;
                strncpy(mine->key, key, sizeof(mine->key) - 1);
                mine->holder = ofd;
                mine->next = g_flocks;
                g_flocks = mine;
            } else {
                /* holder OFD мог умереть и указатель переиспользован:
                   обновляем владельца на текущий ofd. */
                mine->holder = ofd;
            }
            mine->mode = want;
            return 0;
        }
        if (nonblock)
            return -EWOULDBLOCK;
        if (signal_interruptible(sched_get_current()))
            return -EINTR;
        sched_sleep_ms(10);
    }
}

/* ---------- *at семейство ---------- */

static int read_user_path(struct process *p, uint64_t addr, char *out, size_t cap)
{
    return sys_strncpy_from_user(p, out, (const void *)(uintptr_t)addr, cap);
}

int64_t sys_at_common(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                      uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    char path[512];
    char path2[512];
    (void)a6;
    switch (nr) {
    case SYS_mkdirat: {
        char rel[256];
        int r = read_user_path(p, a2, rel, sizeof(rel));
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel, 0, path, sizeof(path));
        if (r < 0)
            return r;
        r = vfs_mkdir(path, (vfs_mode_t)a3);
        if (r == 0)
            inotify_notify_path(path, IN_CREATE_L);
        return r;
    }
    case SYS_mknodat: {
        char rel[256];
        int r = read_user_path(p, a2, rel, sizeof(rel));
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel, 0, path, sizeof(path));
        if (r < 0)
            return r;
        r = vfs_mknod(path, (vfs_mode_t)a3, (vfs_dev_t)a4);
        if (r == 0)
            inotify_notify_path(path, IN_CREATE_L);
        return r;
    }
    case SYS_unlinkat: {
        char rel[256];
        if (a3 & ~0x200ull)
            return -EINVAL;
        int r = read_user_path(p, a2, rel, sizeof(rel));
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel, 0, path, sizeof(path));
        if (r < 0)
            return r;
        if (a3 & 0x200 /* AT_REMOVEDIR */) {
            r = vfs_rmdir(path);
            if (r == 0)
                inotify_notify_path(path, IN_DELETE_L | IN_ISDIR_L);
        } else {
            r = vfs_unlink(path);
            if (r == 0)
                inotify_notify_path(path, IN_DELETE_L);
        }
        return r;
    }
    case SYS_renameat: {
        char rel1[256], rel2[256];
        int r = read_user_path(p, a2, rel1, sizeof(rel1));
        if (r < 0)
            return r;
        r = read_user_path(p, a4, rel2, sizeof(rel2));
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel1, 0, path, sizeof(path));
        if (r < 0)
            return r;
        r = resolve_at(p, a3, rel2, 0, path2, sizeof(path2));
        if (r < 0)
            return r;
        r = vfs_rename(path, path2);
        if (r == 0) {
            inotify_notify_path(path, IN_MOVED_FROM_L);
            inotify_notify_path(path2, IN_MOVED_TO_L);
        }
        return r;
    }
    case SYS_renameat2: {
        char rel1[256], rel2[256];
        int r;
        if ((a5 & ~3ull) || ((a5 & 1) && (a5 & 2)))
            return -EINVAL;
        r = read_user_path(p, a2, rel1, sizeof(rel1));
        if (r < 0)
            return r;
        r = read_user_path(p, a4, rel2, sizeof(rel2));
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel1, 0, path, sizeof(path));
        if (r < 0)
            return r;
        r = resolve_at(p, a3, rel2, 0, path2, sizeof(path2));
        if (r < 0)
            return r;
        if (a5 & 1) { /* NOREPLACE */
            struct vfs_stat st;
            if (vfs_stat(path2, &st) == 0)
                return -EEXIST;
        }
        if (a5 & 2) { /* EXCHANGE */
            char tmp[600], parent[512];
            struct vfs_stat st2;
            char *slash;
            if (vfs_stat(path2, &st2) != 0)
                return -ENOENT;
            /* tmp кладём в каталог path2 (а не внутрь файла path2) */
            strncpy(parent, path2, sizeof(parent) - 1);
            parent[sizeof(parent) - 1] = 0;
            slash = strrchr(parent, '/');
            if (slash == parent)
                parent[1] = 0;
            else if (slash)
                *slash = 0;
            else
                parent[0] = 0;
            snprintf(tmp, sizeof(tmp), "%s/.udrename_tmp_%llu",
                     parent[0] == 0 || parent[1] == 0 ? "" : parent,
                     (unsigned long long)sched_get_time_ns());
            r = vfs_rename(path, tmp);
            if (r < 0)
                return r;
            r = vfs_rename(path2, path);
            if (r < 0) {
                vfs_rename(tmp, path);
                return r;
            }
            return vfs_rename(tmp, path2);
        }
        r = vfs_rename(path, path2);
        if (r == 0) {
            inotify_notify_path(path, IN_MOVED_FROM_L);
            inotify_notify_path(path2, IN_MOVED_TO_L);
        }
        return r;
    }
    case SYS_linkat: {
        char rel1[256], rel2[256];
        int r = read_user_path(p, a2, rel1, sizeof(rel1));
        if (r < 0)
            return r;
        r = read_user_path(p, a4, rel2, sizeof(rel2));
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel1, 0, path, sizeof(path));
        if (r < 0)
            return r;
        r = resolve_at(p, a3, rel2, 0, path2, sizeof(path2));
        if (r < 0)
            return r;
        r = vfs_link(path, path2);
        if (r == 0)
            inotify_notify_path(path2, IN_CREATE_L);
        return r;
    }
    case SYS_symlinkat: {
        char target[512], rel[256];
        int r = read_user_path(p, a1, target, sizeof(target));
        if (r < 0)
            return r;
        r = read_user_path(p, a3, rel, sizeof(rel));
        if (r < 0)
            return r;
        r = resolve_at(p, a2, rel, 0, path, sizeof(path));
        if (r < 0)
            return r;
        r = vfs_symlink(target, path);
        if (r == 0)
            inotify_notify_path(path, IN_CREATE_L);
        return r;
    }
    case SYS_readlinkat: {
        char rel[256];
        char kbuf[512];
        uint64_t bufsiz = a4;
        ssize_t n;
        int r = read_user_path(p, a2, rel, sizeof(rel));
        if (r < 0)
            return r;
        /* readlinkat не имеет флагов: пустой путь -> ENOENT, a5 не используется */
        r = resolve_at(p, a1, rel, 0, path, sizeof(path));
        if (r < 0)
            return r;
        if (bufsiz > sizeof(kbuf))
            bufsiz = sizeof(kbuf);
        n = vfs_readlink(path, kbuf, bufsiz);
        if (n < 0)
            return (int)n;
        if (n > 0 &&
            sys_copy_to_user(p, (void *)(uintptr_t)a3, kbuf, (size_t)n) != 0)
            return -EFAULT;
        return n;
    }
    case SYS_faccessat: {
        char rel[256];
        int r = read_user_path(p, a2, rel, sizeof(rel));
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel, a4, path, sizeof(path));
        if (r < 0)
            return r;
        return vfs_access(path, (int)a3);
    }
    case SYS_fchmodat: {
        char rel[256];
        int r;
        if (a4 & AT_SYMLINK_NOFOLLOW_L)
            return -EOPNOTSUPP;
        r = read_user_path(p, a2, rel, sizeof(rel));
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel, a4, path, sizeof(path));
        if (r < 0)
            return r;
        return vfs_chmod(path, (vfs_mode_t)a3);
    }
    case SYS_fchownat: {
        char rel[256];
        int r = read_user_path(p, a2, rel, sizeof(rel));
        vfs_uid_t uid = (vfs_uid_t)a3;
        vfs_gid_t gid = (vfs_gid_t)a4;
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel, a5, path, sizeof(path));
        if (r < 0)
            return r;
        if ((int64_t)a3 < 0 || (int64_t)a4 < 0) {
            struct vfs_stat st;
            if (vfs_stat(path, &st) != 0)
                return -ENOENT;
            if ((int64_t)a3 < 0)
                uid = st.uid;
            if ((int64_t)a4 < 0)
                gid = st.gid;
        }
        return vfs_chown(path, uid, gid);
    }
    case SYS_utime:
    case SYS_utimes: {
        /* utime(path, struct utimbuf{atime,mtime}|NULL), utimes(path, timeval[2]|NULL) */
        char rel[256];
        int64_t v[4];
        int r = read_user_path(p, a1, rel, sizeof(rel));
        if (r < 0)
            return r;
        r = resolve_at(p, AT_FDCWD_L, rel, 0, path, sizeof(path));
        if (r < 0)
            return r;
        if (!a2) {
            int64_t now = realtime_now_sec();
            return vfs_utimes(path, now, now);
        }
        if (nr == SYS_utime) {
            if (sys_copy_from_user(p, v, (const void *)(uintptr_t)a2, 16) != 0)
                return -EFAULT;
            return vfs_utimes(path, v[0], v[1]);
        }
        /* timeval: {sec, usec} для atime и mtime; usec отбрасываем (точность vfs - секунды) */
        if (sys_copy_from_user(p, v, (const void *)(uintptr_t)a2, 32) != 0)
            return -EFAULT;
        return vfs_utimes(path, v[0], v[2]);
    }
    case SYS_utimensat: {
        char rel[256];
        int64_t times[4];
        int r = read_user_path(p, a2, rel, sizeof(rel));
        uint64_t atflags = a5;
        int64_t atime, mtime;
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel, atflags, path, sizeof(path));
        if (r < 0)
            return r;
        if (!a3) {
            int64_t now = realtime_now_sec();
            return vfs_utimes(path, now, now);
        }
        if (sys_copy_from_user(p, times, (const void *)(uintptr_t)a3, 32) != 0)
            return -EFAULT;
        {
            struct vfs_stat st;
            int64_t now = realtime_now_sec();
            bool have = vfs_stat(path, &st) == 0;
            /* UTIME_NOW=0x3fffffff, UTIME_OMIT=0x3ffffffe в nsec-поле */
            atime = times[1] == 0x3fffffffll ? now
                    : times[1] == 0x3fffffffell ? (have ? st.atime : now)
                                                : times[0];
            mtime = times[3] == 0x3fffffffll ? now
                    : times[3] == 0x3fffffffell ? (have ? st.mtime : now)
                                                : times[2];
        }
        r = vfs_utimes(path, atime, mtime);
        if (r == 0)
            inotify_notify_path(path, IN_ATTRIB_L);
        return r;
    }
    case SYS_futimesat: {
        /* устаревший: dirfd,path,times[{sec,usec}x2] */
        char rel[256];
        int64_t times[4];
        int r = read_user_path(p, a2, rel, sizeof(rel));
        if (r < 0)
            return r;
        r = resolve_at(p, a1, rel, 0, path, sizeof(path));
        if (r < 0)
            return r;
        if (!a3) {
            int64_t now = realtime_now_sec();
            return vfs_utimes(path, now, now);
        }
        if (sys_copy_from_user(p, times, (const void *)(uintptr_t)a3, 32) != 0)
            return -EFAULT;
        return vfs_utimes(path, times[0], times[2]);
    }
    default:
        return -ENOSYS;
    }
}

/* ---------- statx ---------- */

/* newfstatat(dirfd, path, buf, flags): путь относительно dirfd, AT_EMPTY_PATH, AT_SYMLINK_NOFOLLOW. */
int64_t sys_newfstatat(struct process *p, uint64_t dirfd, uint64_t path_addr,
                       uint64_t buf_addr, uint64_t flags)
{
    char rel[256];
    char apath[512];
    struct vfs_stat st;
    int r;
    if (flags & ~(uint64_t)(AT_SYMLINK_NOFOLLOW_L | AT_EMPTY_PATH_L))
        return -EINVAL;
    r = read_user_path(p, path_addr, rel, sizeof(rel));
    if (r < 0)
        return r;
    r = resolve_at(p, dirfd, rel, flags, apath, sizeof(apath));
    if (r < 0)
        return r;
    if (flags & AT_SYMLINK_NOFOLLOW_L)
        r = vfs_lstat(apath, &st);
    else
        r = vfs_stat(apath, &st);
    if (r < 0)
        return r;
    return linux_copy_stat(p, buf_addr, &st);
}

int64_t sys_statx(struct process *p, uint64_t dirfd, uint64_t path_addr,
                  uint64_t flags, uint64_t mask, uint64_t buf_addr)
{
    char rel[256];
    char apath[512];
    struct vfs_stat st;
    uint8_t out[256];
    uint32_t want_mask = (uint32_t)mask;
    uint32_t filled = 0;
    int r;
    memset(&st, 0, sizeof(st));
    memset(out, 0, sizeof(out));
    if (flags & ~(uint64_t)(0x100 | 0x800 | 0x1000 | 0x2000 | 0x4000 | 0x0001))
        return -EINVAL;
    r = read_user_path(p, path_addr, rel, sizeof(rel));
    if (r < 0)
        return r;
    if ((flags & AT_EMPTY_PATH_L) && !rel[0] && (int64_t)dirfd != AT_FDCWD_L) {
        struct open_file_desc *ofd = process_fd_get(p, (int)dirfd);
        if (!ofd)
            return -EBADF;
        if (ofd->kind == OFD_KIND_VFS) {
            r = vfs_fstat(ofd->vfd, &st);
            if (r < 0)
                return r;
        } else if (ofd->kind == OFD_KIND_MEMFD) {
            struct memfd_obj *o = (struct memfd_obj *)ofd->obj;
            st.mode = 0100600;
            st.size = o ? o->size : 0;
            st.nlink = 1;
            st.atime = st.mtime = st.ctime = realtime_now_sec();
        } else if (ofd->kind == OFD_KIND_SOCKET ||
                   ofd->kind == OFD_KIND_UNXSOCK) {
            st.mode = 0140777;
            st.nlink = 1;
        } else {
            return -EINVAL;
        }
    } else {
        r = resolve_at(p, dirfd, rel, flags, apath, sizeof(apath));
        if (r < 0)
            return r;
        if (flags & AT_SYMLINK_NOFOLLOW_L)
            r = vfs_lstat(apath, &st);
        else
            r = vfs_stat(apath, &st);
        if (r < 0)
            return r;
    }
    /* struct statx (256 байт) */
    *(uint32_t *)(out + 4) = 4096;                 /* blksize */
    *(uint16_t *)(out + 28) = (uint16_t)st.mode;   /* mode */
    *(uint32_t *)(out + 16) = st.nlink ? st.nlink : 1;
    *(uint32_t *)(out + 20) = st.uid;
    *(uint32_t *)(out + 24) = st.gid;
    *(uint64_t *)(out + 32) = st.ino;
    *(uint64_t *)(out + 40) = st.size;
    *(uint64_t *)(out + 48) = (st.size + 511) / 512;
    *(int64_t *)(out + 64) = st.atime;
    *(int64_t *)(out + 96) = st.ctime;
    *(int64_t *)(out + 112) = st.mtime;
    *(uint32_t *)(out + 128) = (uint32_t)((st.rdev >> 8) & 0xfff);
    *(uint32_t *)(out + 132) = (uint32_t)((st.rdev & 0xff) | ((st.rdev >> 12) & 0xfff00));
    *(uint32_t *)(out + 136) = (uint32_t)((st.dev >> 8) & 0xfff);
    *(uint32_t *)(out + 140) = (uint32_t)((st.dev & 0xff) | ((st.dev >> 12) & 0xfff00));
    filled = 0x07ff; /* STATX_BASIC_STATS */
    if (want_mask & 0x800) {
        /* btime у нас нет: просто не заполняем и не ставим бит */
    }
    (void)want_mask;
    *(uint32_t *)(out + 0) = filled;
    return sys_copy_to_user(p, (void *)(uintptr_t)buf_addr, out, 256);
}

/* ---------- mincore / mlock заглушки ---------- */

int64_t sys_mincore(struct process *p, uint64_t addr, uint64_t len,
                    uint64_t vec_addr)
{
    uint64_t start = addr & ~4095ull;
    uint64_t pages = (len + 4095) / 4096;
    uint8_t *vec;
    uint64_t i;
    if (len == 0)
        return -EINVAL;
    if (pages > 65536)
        return -ENOMEM;
    vec = (uint8_t *)calloc(1, pages ? pages : 1);
    if (!vec)
        return -ENOMEM;
    for (i = 0; i < pages; i++) {
        uint64_t phys = process_translate(p, start + i * 4096);
        vec[i] = phys ? 1 : 0;
        if (i == 0 && !phys) {
            free(vec);
            return -ENOMEM;
        }
    }
    {
        int r = sys_copy_to_user(p, (void *)(uintptr_t)vec_addr, vec, pages);
        free(vec);
        return r != 0 ? r : 0;
    }
}

/* ---------- освобождение OFD-объектов ---------- */

static void timerfd_free(void *obj) { free(obj); }
static void eventfd_free(void *obj) { free(obj); }
static void signalfd_free(void *obj) { free(obj); }

static void inotify_free(void *obj)
{
    struct inotify_obj *o = (struct inotify_obj *)obj;
    if (!o)
        return;
    for (int i = 0; i < g_inotify_n; i++) {
        if (g_inotify_all[i] == o) {
            g_inotify_all[i] = g_inotify_all[g_inotify_n - 1];
            g_inotify_n--;
            break;
        }
    }
    while (o->watches) {
        struct ino_watch *w = o->watches;
        o->watches = w->next;
        free(w);
    }
    while (o->head) {
        struct ino_event *e = o->head;
        o->head = e->next;
        free(e);
    }
    free(o);
}

void extra_ofd_release(int kind, void *obj)
{
    switch (kind) {
    case OFD_KIND_TIMERFD:
        timerfd_free(obj);
        break;
    case OFD_KIND_EVENTFD:
        eventfd_free(obj);
        break;
    case OFD_KIND_SIGNALFD:
        signalfd_free(obj);
        break;
    case OFD_KIND_INOTIFY:
        inotify_free(obj);
        break;
    case OFD_KIND_PIDFD:
        break; /* obj - просто pid */
    case OFD_KIND_UNXSOCK:
        unix_sock_release(obj);
        break;
    case OFD_KIND_IORING:
        iouring_obj_release(obj);
        break;
    case OFD_KIND_MQ:
        mq_desc_release(obj);
        break;
    default:
        break;
    }
}

void extra_ofd_release_impl(int kind, void *obj)
{
    extra_ofd_release(kind, obj);
}

/* ================= часть 2: POSIX-таймеры, itimer, copy-движок ================= */

#include <mm/pmm.h>

extern uint64_t futex_wake_seq; /* sys_linux.c */

/* ---------- общие времена ---------- */

static uint64_t ts_to_ns(const int64_t *ts)
{
    return (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
}

static bool clockid_valid(uint64_t clockid)
{
    return clockid == 0 || clockid == 1 || clockid == 4 || clockid == 5 ||
           clockid == 6 || clockid == 7 || clockid == 11;
}

/* ---------- POSIX-таймеры ---------- */

struct posix_timer {
    uint64_t owner_pid;
    uint64_t owner_uid;
    int clockid;
    int signo;
    int notify; /* 0 SIGNAL, 1 NONE, 2 THREAD, 4 THREAD_ID */
    int tid;
    uint64_t value;
    bool armed;
    uint64_t next_mono_ns;
    uint64_t interval_ns;
    uint64_t overrun_pending;
};

#define MAX_POSIX_TIMERS 512
static struct posix_timer *g_ptimers[MAX_POSIX_TIMERS];

static struct posix_timer *ptimer_get(struct process *p, int id)
{
    struct posix_timer *t;
    if (id < 1 || id > MAX_POSIX_TIMERS)
        return NULL;
    t = g_ptimers[id - 1];
    if (!t || t->owner_pid != p->pid)
        return NULL;
    return t;
}

int64_t sys_posix_timer(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                        uint64_t a3, uint64_t a4)
{
    uint64_t now = sched_get_time_ns();
    switch (nr) {
    case SYS_timer_create: {
        uint64_t clockid = a1;
        struct posix_timer *t = NULL;
        int id = 0;
        int32_t signo = 14; /* SIGALRM по умолчанию */
        int32_t notify = 0;
        int32_t tid = 0;
        uint64_t value = 0;
        (void)a2;
        if (!clockid_valid(clockid))
            return -EINVAL;
        if (a2) {
            uint8_t sev[64];
            if (sys_copy_from_user(p, sev, (const void *)(uintptr_t)a2, 64) != 0)
                return -EFAULT;
            value = *(uint64_t *)(sev + 0);
            signo = *(int32_t *)(sev + 8);
            notify = *(int32_t *)(sev + 12);
            tid = *(int32_t *)(sev + 32);
        }
        if (notify != 0 && notify != 1 && notify != 2 && notify != 4)
            return -EINVAL;
        if (notify != 1 && (signo < 1 || signo > 64))
            return -EINVAL;
        for (int i = 0; i < MAX_POSIX_TIMERS; i++) {
            if (!g_ptimers[i]) {
                t = (struct posix_timer *)calloc(1, sizeof(*t));
                if (!t)
                    return -ENOMEM;
                g_ptimers[i] = t;
                id = i + 1;
                break;
            }
        }
        if (!t)
            return -EAGAIN;
        t->owner_pid = p->pid;
        t->owner_uid = p->cred.uid;
        t->clockid = (int)clockid;
        t->signo = signo;
        t->notify = notify;
        t->tid = tid;
        t->value = value;
        {
            int32_t id32 = id;
            if (sys_copy_to_user(p, (void *)(uintptr_t)a3, &id32, 4) != 0)
                return -EFAULT;
        }
        return 0;
    }
    case SYS_timer_settime: {
        struct posix_timer *t = ptimer_get(p, (int32_t)(int)a1);
        int64_t nv[4];
        int64_t oldv[4] = {0, 0, 0, 0};
        uint64_t int_ns, val_ns;
        if (!t)
            return -EINVAL;
        if (a2 & ~1ull)
            return -EINVAL;
        if (sys_copy_from_user(p, nv, (const void *)(uintptr_t)a3, 32) != 0)
            return -EFAULT;
        if (t->armed) {
            uint64_t remain = t->next_mono_ns > now ? t->next_mono_ns - now : 0;
            oldv[0] = (int64_t)(t->interval_ns / 1000000000ull);
            oldv[1] = (int64_t)(t->interval_ns % 1000000000ull);
            oldv[2] = (int64_t)(remain / 1000000000ull);
            oldv[3] = (int64_t)(remain % 1000000000ull);
        }
        if (a4) {
            int r = sys_copy_to_user(p, (void *)(uintptr_t)a4, oldv, 32);
            if (r != 0)
                return r;
        }
        int_ns = ts_to_ns(nv);
        val_ns = ts_to_ns(nv + 2);
        t->interval_ns = int_ns;
        t->overrun_pending = 0;
        if (val_ns == 0) {
            t->armed = false;
            return 0;
        }
        if (a2 & 1) { /* TIMER_ABSTIME */
            uint64_t cnow = clock_now_ns(t->clockid);
            uint64_t remain = val_ns > cnow ? val_ns - cnow : 0;
            t->next_mono_ns = now + remain;
        } else {
            t->next_mono_ns = now + val_ns;
        }
        t->armed = true;
        return 0;
    }
    case SYS_timer_gettime: {
        struct posix_timer *t = ptimer_get(p, (int32_t)(int)a1);
        int64_t out[4] = {0, 0, 0, 0};
        if (!t)
            return -EINVAL;
        out[0] = (int64_t)(t->interval_ns / 1000000000ull);
        out[1] = (int64_t)(t->interval_ns % 1000000000ull);
        if (t->armed) {
            uint64_t remain = t->next_mono_ns > now ? t->next_mono_ns - now : 0;
            out[2] = (int64_t)(remain / 1000000000ull);
            out[3] = (int64_t)(remain % 1000000000ull);
        }
        return sys_copy_to_user(p, (void *)(uintptr_t)a2, out, 32);
    }
    case SYS_timer_getoverrun: {
        struct posix_timer *t = ptimer_get(p, (int32_t)(int)a1);
        uint64_t ov;
        if (!t)
            return -EINVAL;
        ov = t->overrun_pending;
        t->overrun_pending = 0;
        return (int64_t)ov;
    }
    case SYS_timer_delete: {
        struct posix_timer *t = ptimer_get(p, (int32_t)(int)a1);
        if (!t)
            return -EINVAL;
        g_ptimers[(int)a1 - 1] = NULL;
        free(t);
        return 0;
    }
    default:
        return -ENOSYS;
    }
}

/* ---------- itimer (REAL/VIRTUAL/PROF) и alarm ---------- */

struct itimer_slot {
    uint64_t pid;
    int which;
    bool armed;
    uint64_t deadline_ns;
    uint64_t interval_ns;
};

#define MAX_ITIMERS 128
static struct itimer_slot g_itimers[MAX_ITIMERS];

static struct itimer_slot *itimer_find(uint64_t pid, int which, bool create)
{
    struct itimer_slot *free_slot = NULL;
    for (int i = 0; i < MAX_ITIMERS; i++) {
        if (g_itimers[i].pid == pid && g_itimers[i].which == which)
            return &g_itimers[i];
        if (!g_itimers[i].pid && !free_slot)
            free_slot = &g_itimers[i];
    }
    if (create && free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        free_slot->pid = pid;
        free_slot->which = which;
        return free_slot;
    }
    return NULL;
}

static int64_t itimer_set(struct process *p, int which, const int64_t *nval,
                          int64_t *old_out)
{
    struct itimer_slot *s = itimer_find(p->pid, which, true);
    uint64_t now = sched_get_time_ns();
    if (!s)
        return -EAGAIN;
    if (old_out) {
        uint64_t remain = (s->armed && s->deadline_ns > now) ? s->deadline_ns - now : 0;
        old_out[0] = (int64_t)(s->interval_ns / 1000000ull);
        old_out[1] = (int64_t)(s->interval_ns % 1000000ull);
        old_out[2] = (int64_t)(remain / 1000000ull);
        old_out[3] = (int64_t)(remain % 1000000ull);
    }
    if (!nval) {
        return 0; /* только чтение старого значения */
    }
    s->interval_ns = ((uint64_t)nval[0] * 1000000ull + (uint64_t)nval[1]) * 1000ull;
    {
        uint64_t v = ((uint64_t)nval[2] * 1000000ull + (uint64_t)nval[3]) * 1000ull;
        if (v == 0) {
            s->armed = false;
        } else {
            s->deadline_ns = now + v;
            s->armed = true;
        }
    }
    return 0;
}

int64_t sys_itimer(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                   uint64_t a3)
{
    (void)a3;
    if (nr == SYS_alarm) {
        int64_t nval[4] = {0, 0, 0, 0};
        int64_t oldv[4];
        uint64_t remain_sec;
        nval[2] = (int64_t)a1;
        if (itimer_set(p, 0, nval, oldv) < 0)
            return -EAGAIN;
        remain_sec = (uint64_t)oldv[2];
        if (oldv[3] > 0)
            remain_sec += (uint64_t)(oldv[3] + 999999) / 1000000ull;
        return (int64_t)remain_sec;
    }
    {
        int which = (int)a1;
        if (which < 0 || which > 2)
            return -EINVAL;
        if (nr == SYS_getitimer) {
            int64_t oldv[4];
            int r = itimer_set(p, which, NULL, oldv);
            if (r < 0)
                return r;
            return sys_copy_to_user(p, (void *)(uintptr_t)a2, oldv, 32);
        }
        /* setitimer */
        {
            int64_t nval[4];
            int64_t oldv[4];
            int r;
            if (a2 && sys_copy_from_user(p, nval, (const void *)(uintptr_t)a2, 32) != 0)
                return -EFAULT;
            r = itimer_set(p, which, a2 ? nval : NULL, a3 ? oldv : NULL);
            if (r < 0)
                return r;
            if (a3)
                return sys_copy_to_user(p, (void *)(uintptr_t)a3, oldv, 32);
            return 0;
        }
    }
}

/* ---------- clock_nanosleep ---------- */

int64_t sys_clock_nanosleep(struct process *p, uint64_t clockid, uint64_t flags,
                            uint64_t req_addr, uint64_t rem_addr)
{
    thread_t *cur = sched_get_current();
    int64_t req[2];
    uint64_t req_ns, deadline;
    uint64_t now_mono = sched_get_time_ns();
    if (!clockid_valid(clockid))
        return -EINVAL;
    if (flags & ~1ull)
        return -EINVAL;
    if (sys_copy_from_user(p, req, (const void *)(uintptr_t)req_addr, 16) != 0)
        return -EFAULT;
    if (req[1] < 0 || req[1] >= 1000000000ll || req[0] < 0)
        return -EINVAL;
    req_ns = ts_to_ns(req);
    if (flags & 1) { /* TIMER_ABSTIME */
        uint64_t cnow = clock_now_ns((int)clockid);
        uint64_t remain = req_ns > cnow ? req_ns - cnow : 0;
        deadline = now_mono + remain;
    } else {
        deadline = now_mono + req_ns;
    }
    for (;;) {
        uint64_t now = sched_get_time_ns();
        if (now >= deadline)
            return 0;
        if (signal_interruptible(cur)) {
            if (rem_addr) {
                uint64_t rem = deadline - now;
                int64_t rem_ts[2];
                rem_ts[0] = (int64_t)(rem / 1000000000ull);
                rem_ts[1] = (int64_t)(rem % 1000000000ull);
                sys_copy_to_user(p, (void *)(uintptr_t)rem_addr, rem_ts, 16);
            }
            return -EINTR;
        }
        {
            uint64_t left_ms = (deadline - now) / 1000000ull;
            sched_sleep_ms(left_ms > 10 ? 10 : (left_ms ? left_ms : 1));
        }
    }
}

/* ---------- tick: таймеры + PDEATHSIG ---------- */

static void pdeath_scan_cb(struct process *x, void *ctx)
{
    (void)ctx;
    struct process *parent;
    if (!x || x->exited || !x->pdeath_signal || x->ppid == 0)
        return;
    parent = process_by_pid(x->ppid);
    if (!parent || parent->exited) {
        int signo = x->pdeath_signal;
        x->pdeath_signal = 0;
        signal_send_to_process(x, signo, -6 /* SI_TKILL */, 0, 0,
                               (uint32_t)x->ppid);
    }
}

static void fire_due_timers(uint64_t now)
{
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) {
        struct posix_timer *t = g_ptimers[i];
        struct process *owner;
        uint64_t n = 1;
        if (!t)
            continue;
        owner = process_by_pid(t->owner_pid);
        if (!owner) {
            g_ptimers[i] = NULL;
            free(t);
            continue;
        }
        if (!t->armed || now < t->next_mono_ns)
            continue;
        if (t->interval_ns) {
            n = 1 + (now - t->next_mono_ns) / t->interval_ns;
            t->next_mono_ns += n * t->interval_ns;
        } else {
            t->armed = false;
        }
        if (n > 1)
            t->overrun_pending += n - 1;
        if (t->notify == 1)
            continue;
        signal_send_to_process(owner, t->signo, -2 /* SI_TIMER */, t->value,
                               (uint32_t)t->owner_uid, (uint32_t)t->owner_pid);
    }
    for (int i = 0; i < MAX_ITIMERS; i++) {
        struct itimer_slot *s = &g_itimers[i];
        struct process *owner;
        int signo;
        if (!s->pid || !s->armed || now < s->deadline_ns)
            continue;
        owner = process_by_pid(s->pid);
        if (!owner) {
            memset(s, 0, sizeof(*s));
            continue;
        }
        if (s->interval_ns) {
            uint64_t n = 1 + (now - s->deadline_ns) / s->interval_ns;
            s->deadline_ns += n * s->interval_ns;
        } else {
            s->armed = false;
        }
        signo = s->which == 0 ? 14 : s->which == 1 ? 26 : 27;
        signal_send_to_process(owner, signo, -6, 0, (uint32_t)owner->cred.uid,
                               (uint32_t)owner->pid);
    }
}

void extra_timers_tick(thread_t *cur)
{
    static uint32_t tickn;
    (void)cur;
    fire_due_timers(sched_get_time_ns());
    if ((tickn++ & 31) == 0)
        process_list_foreach(pdeath_scan_cb, NULL);
}

void signal_timers_tick(thread_t *cur)
{
    extra_timers_tick(cur);
}

/* ---------- copy-движок: sendfile/copy_file_range/splice/tee/vmsplice ---------- */

static int64_t copy_range_loop(struct process *p, struct open_file_desc *in,
                               int64_t in_off, struct open_file_desc *out,
                               int64_t out_off, uint64_t len)
{
    uint8_t *kbuf = (uint8_t *)malloc(8192);
    uint64_t done = 0;
    if (!kbuf)
        return -ENOMEM;
    while (done < len) {
        uint64_t chunk = len - done;
        int64_t r, woff = 0;
        if (chunk > 8192)
            chunk = 8192;
        r = ofd_read_kernel(p, in, kbuf, chunk,
                            in_off >= 0 ? in_off + (int64_t)done : -1);
        if (r < 0) {
            free(kbuf);
            return done ? (int64_t)done : r;
        }
        if (r == 0)
            break;
        while (woff < r) {
            int64_t w = ofd_write_kernel(p, out, kbuf + woff, (uint64_t)(r - woff),
                                         out_off >= 0 ? out_off + (int64_t)done + woff : -1);
            if (w < 0) {
                free(kbuf);
                return done ? (int64_t)done : w;
            }
            if (w == 0) {
                free(kbuf);
                return done ? (int64_t)done : -EIO;
            }
            woff += w;
        }
        done += (uint64_t)r;
    }
    free(kbuf);
    return (int64_t)done;
}

static int copy_off_ptr(struct process *p, uint64_t addr, bool *has, int64_t *val)
{
    *has = addr != 0;
    *val = -1;
    if (!addr)
        return 0;
    if (sys_copy_from_user(p, val, (const void *)(uintptr_t)addr, 8) != 0)
        return -EFAULT;
    if (*val < 0)
        return -EINVAL;
    return 0;
}

static void store_off_ptr(struct process *p, uint64_t addr, int64_t val)
{
    if (addr)
        sys_copy_to_user(p, (void *)(uintptr_t)addr, &val, 8);
}

static bool ofd_seekable(struct open_file_desc *ofd)
{
    return ofd->kind == OFD_KIND_VFS || ofd->kind == OFD_KIND_MEMFD;
}

static int64_t ofd_size_of(struct open_file_desc *ofd)
{
    if (ofd->kind == OFD_KIND_VFS) {
        struct vfs_stat st;
        if (vfs_fstat(ofd->vfd, &st) == 0)
            return (int64_t)st.size;
        return -EINVAL;
    }
    if (ofd->kind == OFD_KIND_MEMFD) {
        struct memfd_obj *o = (struct memfd_obj *)ofd->obj;
        return o ? (int64_t)o->size : 0;
    }
    return -EINVAL;
}

int64_t sys_sendfile(struct process *p, uint64_t out_fd, uint64_t in_fd,
                     uint64_t offset_addr, uint64_t count)
{
    struct open_file_desc *out = process_fd_get(p, (int)out_fd);
    struct open_file_desc *in = process_fd_get(p, (int)in_fd);
    bool has_off;
    int64_t off, r;
    int cr;
    if (!in || !out)
        return -EBADF;
    if (in->kind == OFD_KIND_PIPE || in->kind == OFD_KIND_SOCKET ||
        in->kind == OFD_KIND_UNXSOCK) {
        if (offset_addr)
            return -ESPIPE;
    }
    cr = copy_off_ptr(p, offset_addr, &has_off, &off);
    if (cr < 0)
        return cr;
    r = copy_range_loop(p, in, has_off ? off : -1, out, -1, count);
    if (r > 0 && has_off)
        store_off_ptr(p, offset_addr, off + r);
    return r;
}

int64_t sys_copy_file_range(struct process *p, uint64_t fd_in,
                            uint64_t off_in_addr, uint64_t fd_out,
                            uint64_t off_out_addr, uint64_t len, uint64_t flags)
{
    struct open_file_desc *in = process_fd_get(p, (int)fd_in);
    struct open_file_desc *out = process_fd_get(p, (int)fd_out);
    bool has_in, has_out;
    int64_t off_in, off_out, r;
    int cr;
    if (!in || !out)
        return -EBADF;
    if (flags & ~1ull)
        return -EINVAL;
    cr = copy_off_ptr(p, off_in_addr, &has_in, &off_in);
    if (cr < 0)
        return cr;
    cr = copy_off_ptr(p, off_out_addr, &has_out, &off_out);
    if (cr < 0)
        return cr;
    if (has_in && !ofd_seekable(in))
        return -ESPIPE;
    if (has_out && !ofd_seekable(out))
        return -ESPIPE;
    if (len == 0) {
        int64_t sz = ofd_size_of(in);
        int64_t base = has_in ? off_in : (in->kind == OFD_KIND_MEMFD ? (int64_t)in->pos : 0);
        if (sz < 0)
            return 0;
        len = sz > base ? (uint64_t)(sz - base) : 0;
    }
    r = copy_range_loop(p, in, has_in ? off_in : -1, out, has_out ? off_out : -1, len);
    if (r > 0) {
        if (has_in)
            store_off_ptr(p, off_in_addr, off_in + r);
        if (has_out)
            store_off_ptr(p, off_out_addr, off_out + r);
    }
    return r;
}

int64_t sys_splice(struct process *p, uint64_t fd_in, uint64_t off_in_addr,
                   uint64_t fd_out, uint64_t off_out_addr, uint64_t len,
                   uint64_t flags)
{
    struct open_file_desc *in = process_fd_get(p, (int)fd_in);
    struct open_file_desc *out = process_fd_get(p, (int)fd_out);
    bool has_in, has_out;
    int64_t off_in, off_out, r;
    int cr;
    if (!in || !out)
        return -EBADF;
    if (flags & ~7ull)
        return -EINVAL;
    cr = copy_off_ptr(p, off_in_addr, &has_in, &off_in);
    if (cr < 0)
        return cr;
    cr = copy_off_ptr(p, off_out_addr, &has_out, &off_out);
    if (cr < 0)
        return cr;
    if (has_in && !ofd_seekable(in))
        return -ESPIPE;
    if (has_out && !ofd_seekable(out))
        return -ESPIPE;
    if (len == 0)
        len = 65536;
    r = copy_range_loop(p, in, has_in ? off_in : -1, out, has_out ? off_out : -1, len);
    if (r > 0) {
        if (has_in)
            store_off_ptr(p, off_in_addr, off_in + r);
        if (has_out)
            store_off_ptr(p, off_out_addr, off_out + r);
    }
    return r;
}

int64_t sys_tee(struct process *p, uint64_t fd_in, uint64_t fd_out, uint64_t len,
                uint64_t flags)
{
    struct open_file_desc *in = process_fd_get(p, (int)fd_in);
    struct open_file_desc *out = process_fd_get(p, (int)fd_out);
    uint8_t *kbuf;
    int64_t r, done = 0;
    (void)p;
    if (!in || !out)
        return -EBADF;
    if (flags & ~1ull)
        return -EINVAL;
    if (in->kind != OFD_KIND_PIPE || out->kind != OFD_KIND_PIPE)
        return -EINVAL;
    if (len > (1ull << 20))
        len = 1ull << 20;
    kbuf = (uint8_t *)malloc(len ? len : 1);
    if (!kbuf)
        return -ENOMEM;
    r = pipe_peek_ofd(in, kbuf, len);
    if (r <= 0) {
        free(kbuf);
        return r;
    }
    while (done < r) {
        int64_t w = pipe_write_ofd(out, kbuf + done, (uint64_t)(r - done),
                                   (out->flags & 04000) != 0);
        if (w < 0) {
            free(kbuf);
            return done ? done : w;
        }
        if (w == 0)
            break;
        done += w;
    }
    free(kbuf);
    return done;
}

int64_t sys_vmsplice(struct process *p, uint64_t fd, uint64_t iov_addr,
                     uint64_t nr_segs, uint64_t flags)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    uint8_t *kbuf;
    uint64_t total = 0;
    bool nb;
    if (!ofd)
        return -EBADF;
    if (ofd->kind != OFD_KIND_PIPE)
        return -EINVAL;
    if (flags & ~0xfull)
        return -EINVAL;
    if (nr_segs == 0 || nr_segs > 1024)
        return -EINVAL;
    nb = (ofd->flags & 04000) != 0;
    kbuf = (uint8_t *)malloc(8192);
    if (!kbuf)
        return -ENOMEM;
    for (uint64_t i = 0; i < nr_segs; i++) {
        uint64_t iov[2];
        uint64_t off = 0;
        if (sys_copy_from_user(p, iov, (const void *)(uintptr_t)(iov_addr + i * 16), 16) != 0) {
            free(kbuf);
            return total ? (int64_t)total : -EFAULT;
        }
        while (off < iov[1]) {
            uint64_t chunk = iov[1] - off;
            uint64_t woff = 0;
            if (chunk > 8192)
                chunk = 8192;
            if (sys_copy_from_user(p, kbuf, (const void *)(uintptr_t)(iov[0] + off), chunk) != 0) {
                free(kbuf);
                return total ? (int64_t)total : -EFAULT;
            }
            while (woff < chunk) {
                int64_t w = pipe_write_ofd(ofd, kbuf + woff, chunk - woff, nb);
                if (w < 0) {
                    free(kbuf);
                    return total ? (int64_t)total : w;
                }
                if (w == 0) {
                    free(kbuf);
                    return total ? (int64_t)total : -EIO;
                }
                woff += (uint64_t)w;
                total += (uint64_t)w;
            }
            off += chunk;
        }
    }
    free(kbuf);
    return (int64_t)total;
}

/* ---------- fallocate ---------- */

static int zero_range_ofd(struct process *p, struct open_file_desc *ofd,
                          uint64_t off, uint64_t len)
{
    static const uint8_t zeros[4096];
    while (len > 0) {
        uint64_t chunk = len > sizeof(zeros) ? sizeof(zeros) : len;
        int64_t w = ofd_write_kernel(p, ofd, zeros, chunk, (int64_t)off);
        if (w < 0)
            return (int)w;
        if (w == 0)
            return -EIO;
        off += (uint64_t)w;
        len -= (uint64_t)w;
    }
    return 0;
}

static int ofd_extend_to(struct process *p, struct open_file_desc *ofd,
                         uint64_t size)
{
    (void)p;
    if (ofd->kind == OFD_KIND_VFS) {
        if (!ofd->path[0])
            return -EOPNOTSUPP;
        return vfs_truncate(ofd->path, size);
    }
    if (ofd->kind == OFD_KIND_MEMFD)
        return memfd_truncate_obj((struct memfd_obj *)ofd->obj, size);
    return -EOPNOTSUPP;
}

int64_t sys_fallocate(struct process *p, uint64_t fd, uint64_t mode,
                      uint64_t off, uint64_t len)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    int64_t sz;
    if (!ofd)
        return -EBADF;
    if (ofd->kind != OFD_KIND_VFS && ofd->kind != OFD_KIND_MEMFD)
        return -EOPNOTSUPP;
    if (mode & ~0x17ull)
        return -EOPNOTSUPP;
    if (mode & (8 /* COLLAPSE */ | 32 /* INSERT */))
        return -EOPNOTSUPP;
    if (len == 0)
        return -EINVAL;
    sz = ofd_size_of(ofd);
    if (sz < 0)
        return -EOPNOTSUPP;
    if (mode & 2) { /* PUNCH_HOLE */
        int r = zero_range_ofd(p, ofd, off, len);
        if (r < 0)
            return r;
        if (!(mode & 1) && off + len >= (uint64_t)sz)
            return ofd_extend_to(p, ofd, off);
        return 0;
    }
    if (mode & 16) { /* ZERO_RANGE */
        int r;
        if (off + len > (uint64_t)sz && !(mode & 1)) {
            r = ofd_extend_to(p, ofd, off + len);
            if (r < 0)
                return r;
        }
        if (off < (uint64_t)sz) {
            uint64_t zl = len;
            if (off + zl > (uint64_t)sz)
                zl = (uint64_t)sz - off;
            return zero_range_ofd(p, ofd, off, zl);
        }
        return 0;
    }
    /* обычная аллокация / KEEP_SIZE */
    if (mode & 1)
        return 0;
    if (off + len > (uint64_t)sz)
        return ofd_extend_to(p, ofd, off + len);
    return 0;
}

/* ---------- statfs / fstatfs ---------- */

int64_t sys_statfs_common(struct process *p, uint64_t path_addr, uint64_t buf,
                          int which_fd, uint64_t fd)
{
    char apath[512];
    struct vfs_statfs vs;
    uint8_t out[120];
    uint64_t magic, bsize;
    int r;
    memset(&vs, 0, sizeof(vs));
    memset(out, 0, sizeof(out));
    if (which_fd) {
        struct open_file_desc *ofd = process_fd_get(p, (int)fd);
        if (!ofd)
            return -EBADF;
        if (ofd->kind == OFD_KIND_MEMFD) {
            /* memfd живёт в tmpfs-подобной памяти */
            vs.block_size = 4096;
            vs.blocks = 1ull << 20;
            vs.blocks_free = vs.blocks;
            vs.files = 1ull << 20;
            vs.files_free = vs.files;
            strcpy(vs.fstype, "tmpfs");
        } else {
            if (ofd->kind != OFD_KIND_VFS || !ofd->path[0])
                return -ENODEV;
            r = vfs_statfs(ofd->path, &vs);
            if (r < 0)
                return r;
        }
    } else {
        char upath[256];
        r = sys_strncpy_from_user(p, upath, (const void *)(uintptr_t)path_addr,
                                  sizeof(upath));
        if (r < 0)
            return r;
        r = sys_make_absolute(p, upath, apath, sizeof(apath));
        if (r < 0)
            return r;
        normalize_path(apath);
        r = vfs_statfs(apath, &vs);
        if (r < 0)
            return r;
    }
    bsize = vs.block_size ? vs.block_size : 4096;
    if (strstr(vs.fstype, "ext"))
        magic = 0xEF53ull;
    else if (strstr(vs.fstype, "fat") || strstr(vs.fstype, "FAT") ||
             strstr(vs.fstype, "vfat"))
        magic = 0x4d44ull;
    else if (strstr(vs.fstype, "tmpfs"))
        magic = 0x01021994ull;
    else
        magic = 0xEF53ull;
    *(uint64_t *)(out + 0) = magic;
    *(uint64_t *)(out + 8) = bsize;
    *(uint64_t *)(out + 16) = vs.blocks;
    *(uint64_t *)(out + 24) = vs.blocks_free;
    *(uint64_t *)(out + 32) = vs.blocks_free;
    *(uint64_t *)(out + 40) = vs.files;
    *(uint64_t *)(out + 48) = vs.files_free;
    *(uint64_t *)(out + 64) = 255; /* f_namelen */
    *(uint64_t *)(out + 72) = bsize; /* f_frsize */
    return sys_copy_to_user(p, (void *)(uintptr_t)buf, out, 120);
}

/* ================= часть 2б: prctl, ptrace, seccomp, mount, прочее ================= */

int64_t seccomp_install_strict(struct process *p);
int64_t seccomp_install_filter(struct process *p, uint64_t fprog_addr);
int seccomp_mode_of(struct process *p);

/* ---------- prctl ---------- */

int64_t sys_prctl(struct process *p, thread_t *cur, uint64_t option,
                  uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)cur; (void)a4; (void)a5;
    switch (option) {
    case 15: { /* PR_SET_NAME */
        char tmp[16];
        int r = sys_strncpy_from_user(p, tmp, (const void *)(uintptr_t)a2, sizeof(tmp));
        if (r < 0)
            return r;
        tmp[15] = 0;
        memcpy(p->comm, tmp, sizeof(p->comm));
        return 0;
    }
    case 16: /* PR_GET_NAME */
        return sys_copy_to_user(p, (void *)(uintptr_t)a2, p->comm, 16);
    case 1: /* PR_SET_PDEATHSIG */
        if (a2 > 64)
            return -EINVAL;
        p->pdeath_signal = (int)a2;
        return 0;
    case 2: { /* PR_GET_PDEATHSIG */
        int32_t v = p->pdeath_signal;
        return sys_copy_to_user(p, (void *)(uintptr_t)a2, &v, 4);
    }
    case 4: /* PR_SET_DUMPABLE */
        if (a2 > 2)
            return -EINVAL;
        p->dumpable = (int)a2;
        return 0;
    case 3: /* PR_GET_DUMPABLE */
        return p->dumpable ? p->dumpable : 1;
    case 38: /* PR_SET_NO_NEW_PRIVS */
        if (a2 != 1)
            return -EINVAL;
        p->no_new_privs = 1;
        return 0;
    case 39: /* PR_GET_NO_NEW_PRIVS */
        return p->no_new_privs;
    case 28: /* PR_SET_SECUREBITS */
        if (a2 & ~63ull)
            return -EINVAL;
        if ((a2 & 1) && !(p->securebits & 2)) {
            /* SECBIT_KEEP_CAPS_LOCKED без KEEP_CAPS_MAX запрещён ядром грубо;
               не усложняем — принимаем любое значение из разрешённых битов. */
        }
        p->securebits = (int)a2;
        return 0;
    case 23: /* PR_CAPBSET_READ */
        if (a2 > 40)
            return -EINVAL;
        return ((p->cap_dropped >> a2) & 1) ? 0 : 1;
    case 24: /* PR_CAPBSET_DROP */
        if (a2 > 40)
            return -EINVAL;
        p->cap_dropped |= 1ull << a2;
        return 0;
    case 21: /* PR_GET_SECCOMP */
        return seccomp_mode_of(p);
    case 22: /* PR_SET_SECCOMP */
        if (a2 == 1)
            return seccomp_install_strict(p);
        if (a2 == 2)
            return seccomp_install_filter(p, a3);
        return -EINVAL;
    case 26: /* PR_SET_TSC */
        if (a2 != 1 && a2 != 2)
            return -EINVAL;
        return 0;
    case 25: { /* PR_GET_TSC */
        int32_t v = 1; /* PR_TSC_ENABLE */
        return sys_copy_to_user(p, (void *)(uintptr_t)a2, &v, 4);
    }
    case 41: /* PR_SET_THP_DISABLE */
        if (a2 > 1)
            return -EINVAL;
        return 0;
    case 42: /* PR_GET_THP_DISABLE */
        return 0;
    case 47: /* PR_CAP_AMBIENT */
        if (a2 == 1) /* IS_SET */
            return 0;
        return -EINVAL;
    case 52: { /* PR_GET_SPECULATION_CTRL */
        int32_t v = 0; /* PR_SPEC_NOT_AFFECTED */
        if (a2 > 1 || !a3)
            return -EINVAL;
        return sys_copy_to_user(p, (void *)(uintptr_t)a3, &v, 4);
    }
    case 53: /* PR_SET_SPECULATION_CTRL */
        return -EINVAL;
    case 33: /* PR_MCE_KILL */
    case 34: /* PR_MCE_KILL_GET */
        return 0;
    case 0x53564d41: /* PR_SET_VMA */
        return 0;
    default:
        return -EINVAL;
    }
}

/* ---------- ptrace ---------- */

static struct process *ptrace_proc_of(uint64_t pid, thread_t **t_out)
{
    thread_t *t = sched_get_by_tid(pid);
    if (t) {
        if (t_out)
            *t_out = t;
        return t->process;
    }
    {
        struct process *pr = process_by_pid(pid);
        if (pr && t_out)
            *t_out = sched_get_by_tid(pr->pid);
        return pr;
    }
}

static int ptrace_read_bytes(struct process *target, uint64_t addr, void *dst,
                             uint64_t n)
{
    uint8_t *d = (uint8_t *)dst;
    uint64_t hhdm = pmm_get_hhdmoffset();
    for (uint64_t i = 0; i < n; i++) {
        uint64_t phys = process_translate(target, addr + i);
        if (!phys)
            return -EIO;
        d[i] = *(uint8_t *)(uintptr_t)(phys + hhdm);
    }
    return 0;
}

static int ptrace_write_bytes(struct process *target, uint64_t addr,
                              const void *src, uint64_t n)
{
    const uint8_t *d = (const uint8_t *)src;
    uint64_t hhdm = pmm_get_hhdmoffset();
    for (uint64_t i = 0; i < n; i++) {
        uint64_t phys = process_translate(target, addr + i);
        if (!phys)
            return -EIO;
        *(uint8_t *)(uintptr_t)(phys + hhdm) = d[i];
    }
    return 0;
}

static void regs_to_user(const thread_t *t, uint64_t u[27])
{
    const uint64_t *s = t->saved_regs;
    memset(u, 0, 27 * sizeof(uint64_t));
    u[0] = s[0];  u[1] = s[1];  u[2] = s[2];  u[3] = s[3];
    u[4] = s[8];  u[5] = s[13]; u[6] = s[4];  u[7] = s[5];
    u[8] = s[6];  u[9] = s[7];  u[10] = s[14]; u[11] = s[12];
    u[12] = s[11]; u[13] = s[10]; u[14] = s[9];
    u[15] = t->last_syscall_nr;
    u[16] = s[16]; u[17] = 0x33; u[18] = s[4]; u[19] = s[15];
    u[20] = 0x2b; u[21] = t->fs_base; u[22] = t->gs_base;
    u[23] = 0x2b; u[24] = 0x2b; u[25] = 0; u[26] = 0;
}

static void regs_from_user(thread_t *t, const uint64_t u[27])
{
    uint64_t *s = t->saved_regs;
    s[0] = u[0]; s[1] = u[1]; s[2] = u[2]; s[3] = u[3];
    s[8] = u[4]; s[13] = u[5]; s[4] = u[6]; s[5] = u[7];
    s[6] = u[8]; s[7] = u[9]; s[14] = u[10]; s[12] = u[11];
    s[11] = u[12]; s[10] = u[13]; s[9] = u[14];
    s[16] = u[16]; s[15] = u[19];
    if (u[21])
        t->fs_base = u[21];
    if (u[22])
        t->gs_base = u[22];
    t->regs_dirty = true;
}

static bool ptrace_is_tracer(struct process *tgt, struct process *p)
{
    return tgt && p && tgt->ptrace_tracer == p->pid;
}

static void ptrace_resume(struct process *tgt, thread_t *t, bool syscall_mode,
                          uint64_t signo)
{
    tgt->stopped = false;
    tgt->ptrace_stopped = false;
    tgt->stop_reported = false;
    if (t) {
        t->ptrace_syscall = syscall_mode;
        t->ptrace_singlestep = false;
    }
    if (signo >= 1 && signo <= 64)
        signal_send_to_process(tgt, (int)signo, -128 /* SI_KERNEL */, 0, 0,
                               (uint32_t)tgt->pid);
    sched_wake_process_threads(tgt);
}

int64_t sys_ptrace(struct process *p, thread_t *cur, uint64_t request,
                   uint64_t pid, uint64_t addr, uint64_t data)
{
    thread_t *t = NULL;
    struct process *tgt = NULL;
    (void)cur;
    switch (request) {
    case 0: /* PTRACE_TRACEME */
        p->ptrace_tracer = p->ppid;
        return 0;
    case 16: { /* ATTACH */
        tgt = ptrace_proc_of(pid, &t);
        if (!tgt || tgt->exited)
            return -ESRCH;
        if (tgt == p)
            return -EPERM;
        if (tgt->ptrace_tracer && tgt->ptrace_tracer != p->pid)
            return -EPERM;
        tgt->ptrace_tracer = p->pid;
        tgt->ptrace_stopped = true;
        tgt->stopped = true;
        tgt->stop_signal = 5; /* SIGTRAP */
        tgt->stop_reported = false;
        sched_wake_process_threads(tgt);
        return 0;
    }
    case 0x4206: { /* SEIZE: без SIGTRAP-останова */
        tgt = ptrace_proc_of(pid, &t);
        if (!tgt || tgt->exited)
            return -ESRCH;
        if (tgt == p)
            return -EPERM;
        if (tgt->ptrace_tracer && tgt->ptrace_tracer != p->pid)
            return -EPERM;
        tgt->ptrace_tracer = p->pid;
        tgt->ptrace_stopped = true;
        return 0;
    }
    case 0x4207: { /* INTERRUPT */
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        tgt->stopped = true;
        tgt->stop_signal = 5;
        tgt->stop_reported = false;
        sched_wake_process_threads(tgt);
        return 0;
    }
    case 17: { /* DETACH */
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        tgt->ptrace_tracer = 0;
        if (t)
            t->ptrace_syscall = false;
        ptrace_resume(tgt, t, false, data);
        return 0;
    }
    case 7: /* CONT */
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        ptrace_resume(tgt, t, false, data);
        return 0;
    case 9: { /* SINGLESTEP: TF в rflags -> #DB после одной инструкции */
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        if (!t)
            return -ESRCH;
        ptrace_resume(tgt, t, false, data);
        t->ptrace_singlestep = true;
        t->saved_regs[4] |= 0x100; /* saved_regs[4] = r11 = зеркало rflags */
        t->regs_dirty = true;
        return 0;
    }
    case 24: { /* SYSCALL */
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        ptrace_resume(tgt, t, true, data);
        return 0;
    }
    case 8: /* KILL */
        tgt = ptrace_proc_of(pid, &t);
        if (!tgt)
            return -ESRCH;
        signal_send_to_process(tgt, 9, -128, 0, 0, (uint32_t)p->pid);
        return 0;
    case 1: /* PEEKTEXT */
    case 2: { /* PEEKDATA */
        uint64_t word;
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        if (ptrace_read_bytes(tgt, addr, &word, 8) < 0)
            return -EIO;
        return (int64_t)word;
    }
    case 4: /* POKETEXT */
    case 5: { /* POKEDATA */
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        return ptrace_write_bytes(tgt, addr, &data, 8);
    }
    case 12: { /* GETREGS */
        uint64_t u[27];
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        if (!t)
            return -ESRCH;
        regs_to_user(t, u);
        return sys_copy_to_user(p, (void *)(uintptr_t)data, u, sizeof(u));
    }
    case 13: { /* SETREGS */
        uint64_t u[27];
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        if (!t)
            return -ESRCH;
        if (sys_copy_from_user(p, u, (const void *)(uintptr_t)data, sizeof(u)) != 0)
            return -EFAULT;
        regs_from_user(t, u);
        return 0;
    }
    case 14: { /* GETFPREGS: нули */
        uint8_t z[512];
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        memset(z, 0, sizeof(z));
        return sys_copy_to_user(p, (void *)(uintptr_t)data, z, sizeof(z));
    }
    case 15: /* SETFPREGS */
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        return 0;
    case 0x4204: { /* GETREGSET: addr=NT_*, data=iovec* */
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        if (!t)
            return -ESRCH;
        {
            uint64_t iov[2];
            uint64_t u[27];
            uint8_t *buf;
            uint64_t n;
            if (sys_copy_from_user(p, iov, (const void *)(uintptr_t)data, 16) != 0)
                return -EFAULT;
            if (addr == 2) { /* NT_FPREGSET */
                n = iov[1] < 512 ? iov[1] : 512;
                buf = (uint8_t *)calloc(1, n ? n : 1);
                if (!buf)
                    return -ENOMEM;
                memset(buf, 0, n);
                if (sys_copy_to_user(p, (void *)(uintptr_t)iov[0], buf, n) != 0) {
                    free(buf);
                    return -EFAULT;
                }
                free(buf);
                iov[1] = n;
                return sys_copy_to_user(p, (void *)(uintptr_t)(data + 8), &iov[1], 8);
            }
            if (addr != 1)
                return -EINVAL;
            if (iov[1] < sizeof(u))
                return -EINVAL;
            regs_to_user(t, u);
            if (sys_copy_to_user(p, (void *)(uintptr_t)iov[0], u, sizeof(u)) != 0)
                return -EFAULT;
            iov[1] = sizeof(u);
            return sys_copy_to_user(p, (void *)(uintptr_t)(data + 8), &iov[1], 8);
        }
    }
    case 0x4205: { /* SETREGSET */
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        if (!t)
            return -ESRCH;
        {
            uint64_t iov[2];
            uint64_t u[27];
            if (sys_copy_from_user(p, iov, (const void *)(uintptr_t)data, 16) != 0)
                return -EFAULT;
            if (addr != 1)
                return addr == 2 ? 0 : -EINVAL; /* FP: принимаем молча */
            if (iov[1] < sizeof(u))
                return -EINVAL;
            if (sys_copy_from_user(p, u, (const void *)(uintptr_t)iov[0], sizeof(u)) != 0)
                return -EFAULT;
            regs_from_user(t, u);
            iov[1] = sizeof(u);
            return sys_copy_to_user(p, (void *)(uintptr_t)(data + 8), &iov[1], 8);
        }
    }
    case 0x4200: { /* SETOPTIONS */
        const uint64_t known = 0x1ff | (1ull << 17);
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        if (data & ~known)
            return -EINVAL;
        if (t)
            t->ptrace_options = (uint32_t)data;
        return 0;
    }
    case 0x4201: { /* GETEVENTMSG */
        uint64_t v = 0;
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        return sys_copy_to_user(p, (void *)(uintptr_t)data, &v, 8);
    }
    case 0x4202: { /* GETSIGINFO */
        uint8_t info[128];
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        memset(info, 0, sizeof(info));
        *(int32_t *)(info + 0) = tgt->stop_signal ? tgt->stop_signal : 5;
        return sys_copy_to_user(p, (void *)(uintptr_t)data, info, 128);
    }
    case 0x4203: /* SETSIGINFO */
        tgt = ptrace_proc_of(pid, &t);
        return ptrace_is_tracer(tgt, p) ? 0 : -EPERM;
    case 0x4209: { /* PEEKSIGINFO */
        uint8_t args[24];
        tgt = ptrace_proc_of(pid, &t);
        if (!ptrace_is_tracer(tgt, p))
            return -EPERM;
        if (sys_copy_from_user(p, args, (const void *)(uintptr_t)data, 24) != 0)
            return -EFAULT;
        memset(args + 8, 0, 4); /* nr = 0: очередей siginfo не храним */
        return sys_copy_to_user(p, (void *)(uintptr_t)data, args, 24);
    }
    default:
        return -EIO;
    }
}

/* Останов трассируемого потока на входе/выходе сисколла (PTRACE_SYSCALL). */
void ptrace_syscall_stop_hook(struct process *p, thread_t *cur,
                              struct syscall_regs *regs, bool entry,
                              int64_t ret)
{
    uint64_t tracer_pid;
    int signo;
    if (!cur || !p || !regs)
        return;
    if (!cur->ptrace_syscall)
        return;
    tracer_pid = p->ptrace_tracer;
    if (!tracer_pid) {
        cur->ptrace_syscall = false;
        return;
    }
    if (!process_by_pid(tracer_pid)) {
        p->ptrace_tracer = 0;
        p->stopped = false;
        cur->ptrace_syscall = false;
        return;
    }
    memcpy(cur->saved_regs, regs, sizeof(cur->saved_regs));
    if (!entry)
        cur->saved_regs[14] = (uint64_t)ret; /* rax = результат */
    signo = (cur->ptrace_options & 1) ? (5 | 0x80) : 5;
    p->stopped = true;
    p->ptrace_stopped = true;
    p->stop_signal = signo;
    p->stop_reported = false;
    {
        struct process *tracer = process_by_pid(tracer_pid);
        if (tracer)
            sched_wake_process_threads(tracer);
    }
    while (p->stopped) {
        if (p->ptrace_tracer != tracer_pid)
            break;
        if (!process_by_pid(tracer_pid)) {
            p->ptrace_tracer = 0;
            p->stopped = false;
            cur->ptrace_syscall = false;
            break;
        }
        /* SIGKILL не должен ждать трассировщика вечно */
        if ((p->sig_pending & (1ull << 8)) && !(cur->sig_blocked & (1ull << 8)))
            break;
        sched_sleep_ms(2);
    }
    if (cur->regs_dirty) {
        memcpy(regs, cur->saved_regs, sizeof(cur->saved_regs));
        cur->regs_dirty = false;
    }
}

/* ---------- seccomp (classic BPF) ---------- */

#define SECCOMP_RET_KILL_THREAD_L 0x00000000u
#define SECCOMP_RET_KILL_PROCESS_L 0x80000000u
#define SECCOMP_RET_TRAP_L 0x00030000u
#define SECCOMP_RET_ERRNO_L 0x00050000u
#define SECCOMP_RET_TRACE_L 0x7ff00000u
#define SECCOMP_RET_LOG_L 0x7ffc0000u
#define SECCOMP_RET_ALLOW_L 0x7fff0000u

struct sock_insn {
    uint16_t code;
    uint8_t jt;
    uint8_t jf;
    uint32_t k;
};

struct sock_filter_prog {
    uint16_t len;
    int mode; /* 1 strict, 2 filter */
    struct sock_insn *insns;
    struct sock_filter_prog *next;
};

static uint32_t bpf_run(const struct sock_filter_prog *f, uint64_t nr,
                        const uint64_t args[6])
{
    uint32_t w[16];
    uint32_t A = 0, X = 0;
    int pc = 0;
    w[0] = (uint32_t)nr;
    w[1] = 0xC000003Eu; /* AUDIT_ARCH_X86_64 */
    w[2] = 0;
    w[3] = 0;
    for (int i = 0; i < 6; i++) {
        w[4 + i * 2] = (uint32_t)args[i];
        w[5 + i * 2] = (uint32_t)(args[i] >> 32);
    }
    while (pc >= 0 && pc < f->len) {
        struct sock_insn in = f->insns[pc];
        uint16_t code = in.code;
        if (code == 0x20) { /* LD_W_ABS */
            if ((in.k & 3) || in.k >= 64)
                return SECCOMP_RET_ERRNO_L | 1;
            A = w[in.k / 4];
            pc++;
        } else if (code == 0x80) { /* LD_W_LEN */
            A = 64;
            pc++;
        } else if (code == 0x61) { /* LDX_W_ABS */
            if ((in.k & 3) || in.k >= 64)
                return SECCOMP_RET_ERRNO_L | 1;
            X = w[in.k / 4];
            pc++;
        } else if (code == 0x81) { /* LDX_W_LEN */
            X = 64;
            pc++;
        } else if (code == 0x87) { /* TAX */
            X = A;
            pc++;
        } else if (code == 0x97) { /* TXA */
            A = X;
            pc++;
        } else if (code == 0x16) { /* RET_A */
            return A;
        } else if ((code & 0x07) == 0x04) { /* ALU */
            uint32_t v = (code & 0x08) ? X : in.k;
            switch (code & 0xf0) {
            case 0x00: A = A + v; break;
            case 0x10: A = A - v; break;
            case 0x20: A = A * v; break;
            case 0x30: A = v ? A / v : 0; break;
            case 0x40: A = A | v; break;
            case 0x50: A = A & v; break;
            case 0x60: A = A << (v & 31); break;
            case 0x70: A = A >> (v & 31); break;
            case 0x80: A = (uint32_t)(-(int32_t)A); break;
            case 0x90: A = v ? A % v : 0; break;
            case 0xa0: A = A ^ v; break;
            default: return SECCOMP_RET_ERRNO_L | 1;
            }
            pc++;
        } else if (code == 0x05) { /* JA */
            pc += (int)in.k + 1;
        } else if ((code & 0x07) == 0x05) { /* JEQ/JGT/JGE/JSET (+X: бит 0x08) */
            uint32_t v = (code & 0x08) ? X : in.k;
            bool cond;
            switch (code & 0xf0) {
            case 0x10: cond = A == v; break;
            case 0x20: cond = A > v; break;
            case 0x30: cond = A >= v; break;
            case 0x40: cond = (A & v) != 0; break;
            default: return SECCOMP_RET_ERRNO_L | 1;
            }
            pc += cond ? (int)in.jt + 1 : (int)in.jf + 1;
        } else {
            return SECCOMP_RET_ERRNO_L | 1;
        }
    }
    return SECCOMP_RET_ERRNO_L | 1;
}

static int seccomp_apply_action(struct process *p, uint32_t act)
{
    thread_t *cur = sched_get_current();
    if (act == SECCOMP_RET_ALLOW_L || act == SECCOMP_RET_LOG_L)
        return 0;
    if (act == SECCOMP_RET_TRACE_L)
        return 0; /* без трассировщика пропускаем */
    if ((act & 0xffff0000u) == SECCOMP_RET_ERRNO_L) {
        uint32_t e = act & 0xffff;
        return -(int)(e ? e : 1);
    }
    if (act == SECCOMP_RET_KILL_PROCESS_L || act == SECCOMP_RET_KILL_THREAD_L) {
        signal_terminate_process(p, cur, 9);
        return -EINTR;
    }
    if (act == SECCOMP_RET_TRAP_L) {
        signal_send_to_process(p, 31 /* SIGSYS */, 1 /* SYS_SECCOMP */, 0, 0,
                               (uint32_t)p->pid);
        return -EINTR;
    }
    return -EPERM;
}

int64_t seccomp_check(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                      uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    struct sock_filter_prog *f;
    uint64_t args[6];
    if (!p || !p->seccomp_filter)
        return 0;
    args[0] = a1; args[1] = a2; args[2] = a3;
    args[3] = a4; args[4] = a5; args[5] = a6;
    for (f = (struct sock_filter_prog *)p->seccomp_filter; f; f = f->next) {
        if (f->mode == 1) { /* strict: только read/write/exit/rt_sigreturn */
            if (nr == 0 || nr == 1 || nr == 60 || nr == 15)
                continue;
            signal_terminate_process(p, sched_get_current(), 9);
            return -EINTR;
        }
        {
            uint32_t act = bpf_run(f, nr, args);
            int r = seccomp_apply_action(p, act);
            if (r != 0)
                return r;
        }
    }
    return 0;
}

static int seccomp_push(struct process *p, struct sock_filter_prog *f)
{
    f->next = (struct sock_filter_prog *)p->seccomp_filter;
    p->seccomp_filter = f;
    return 0;
}

int64_t seccomp_install_strict(struct process *p)
{
    struct sock_filter_prog *f =
        (struct sock_filter_prog *)calloc(1, sizeof(*f));
    if (!f)
        return -ENOMEM;
    f->mode = 1;
    f->len = 0;
    return seccomp_push(p, f);
}

int64_t seccomp_install_filter(struct process *p, uint64_t fprog_addr)
{
    uint8_t hdr[16];
    uint16_t len;
    uint64_t filter_ptr;
    struct sock_filter_prog *f;
    if (sys_copy_from_user(p, hdr, (const void *)(uintptr_t)fprog_addr, 16) != 0)
        return -EFAULT;
    len = *(uint16_t *)(hdr + 0);
    filter_ptr = *(uint64_t *)(hdr + 8);
    if (len == 0 || len > 4096)
        return -EINVAL;
    f = (struct sock_filter_prog *)calloc(1, sizeof(*f));
    if (!f)
        return -ENOMEM;
    f->insns = (struct sock_insn *)malloc((size_t)len * sizeof(struct sock_insn));
    if (!f->insns) {
        free(f);
        return -ENOMEM;
    }
    if (sys_copy_from_user(p, f->insns, (const void *)(uintptr_t)filter_ptr,
                           (size_t)len * sizeof(struct sock_insn)) != 0) {
        free(f->insns);
        free(f);
        return -EFAULT;
    }
    if (f->insns[len - 1].code != 0x16) { /* последняя инструкция обязана быть RET */
        free(f->insns);
        free(f);
        return -EINVAL;
    }
    f->len = len;
    f->mode = 2;
    return seccomp_push(p, f);
}

int seccomp_mode_of(struct process *p)
{
    struct sock_filter_prog *f;
    int mode = 0;
    for (f = (struct sock_filter_prog *)p->seccomp_filter; f; f = f->next) {
        if (f->mode == 2)
            return 2;
        mode = 1;
    }
    return mode;
}

static bool seccomp_action_known(uint32_t act)
{
    if (act == SECCOMP_RET_KILL_THREAD_L || act == SECCOMP_RET_KILL_PROCESS_L ||
        act == SECCOMP_RET_TRAP_L || act == SECCOMP_RET_TRACE_L ||
        act == SECCOMP_RET_LOG_L || act == SECCOMP_RET_ALLOW_L)
        return true;
    return (act & 0xffff0000u) == SECCOMP_RET_ERRNO_L;
}

int64_t sys_seccomp(struct process *p, uint64_t operation, uint64_t flags,
                    uint64_t args_addr)
{
    switch (operation) {
    case 0: /* SECCOMP_SET_MODE_STRICT */
        if (flags != 0)
            return -EINVAL;
        return seccomp_install_strict(p);
    case 1: /* SECCOMP_SET_MODE_FILTER */
        if (flags & ~1ull) /* только TSYNC */
            return -EINVAL;
        return seccomp_install_filter(p, args_addr);
    case 2: { /* SECCOMP_GET_ACTION_AVAIL */
        uint32_t act;
        if (sys_copy_from_user(p, &act, (const void *)(uintptr_t)args_addr, 4) != 0)
            return -EFAULT;
        return seccomp_action_known(act) ? 0 : -EINVAL;
    }
    default:
        return -EINVAL;
    }
}

/* ---------- mount / umount2 / pivot_root / chroot ---------- */

#define MS_RDONLY_L 1
#define MS_REMAP_L 32
#define MS_MOVE_L 2048
#define MS_BIND_L 4096

static int read_user_str512(struct process *p, uint64_t addr, char *out, size_t cap)
{
    if (!addr) {
        out[0] = 0;
        return 0;
    }
    {
        int r = sys_strncpy_from_user(p, out, (const void *)(uintptr_t)addr, cap);
        return r < 0 ? r : 0;
    }
}

static int mount_ensure_dir(const char *abs)
{
    struct vfs_stat st;
    if (vfs_stat(abs, &st) == 0)
        return S_ISDIR(st.mode) ? 0 : -ENOTDIR;
    {
        int r = vfs_mkdir(abs, 0755);
        return r == 0 || r == -EEXIST ? 0 : r;
    }
}

int64_t sys_mount_family(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4, uint64_t a5)
{
    char src[512], tgt[512], fstype[128], data[512];
    char asrc[512], atgt[512];
    int r;
    switch (nr) {
    case SYS_chroot: {
        struct vfs_stat st;
        r = read_user_str512(p, a1, tgt, sizeof(tgt));
        if (r < 0)
            return r;
        r = sys_make_absolute(p, tgt, atgt, sizeof(atgt));
        if (r < 0)
            return r;
        normalize_path(atgt);
        r = vfs_stat(atgt, &st);
        if (r < 0)
            return r;
        if (!S_ISDIR(st.mode))
            return -ENOTDIR;
        strncpy(p->chroot_path, atgt, sizeof(p->chroot_path) - 1);
        p->chroot_path[sizeof(p->chroot_path) - 1] = 0;
        strcpy(p->cwd, "/");
        return 0;
    }
    case SYS_umount2:
        r = read_user_str512(p, a1, tgt, sizeof(tgt));
        if (r < 0)
            return r;
        r = sys_make_absolute(p, tgt, atgt, sizeof(atgt));
        if (r < 0)
            return r;
        normalize_path(atgt);
        return vfs_umount(atgt);
    case SYS_pivot_root: {
        struct vfs_stat st;
        size_t nl;
        r = read_user_str512(p, a1, src, sizeof(src));
        if (r < 0)
            return r;
        r = read_user_str512(p, a2, tgt, sizeof(tgt));
        if (r < 0)
            return r;
        r = sys_make_absolute(p, src, asrc, sizeof(asrc));
        if (r < 0)
            return r;
        normalize_path(asrc);
        r = sys_make_absolute(p, tgt, atgt, sizeof(atgt));
        if (r < 0)
            return r;
        normalize_path(atgt);
        if (vfs_stat(asrc, &st) < 0)
            return -ENOENT;
        if (!S_ISDIR(st.mode))
            return -ENOTDIR;
        if (vfs_stat(atgt, &st) < 0)
            return -ENOENT;
        nl = strlen(asrc);
        if (strncmp(atgt, asrc, nl) != 0 || (atgt[nl] != 0 && atgt[nl] != '/'))
            return -EINVAL; /* put_old обязан быть внутри new_root */
        /* пробуем настоящий mount поверх "/"; при неудаче — per-process chroot */
        r = vfs_mount(asrc, "/", NULL, MS_BIND_L, NULL);
        if (r == 0)
            return 0;
        strncpy(p->chroot_path, asrc, sizeof(p->chroot_path) - 1);
        p->chroot_path[sizeof(p->chroot_path) - 1] = 0;
        strcpy(p->cwd, "/");
        return 0;
    }
    case SYS_mount: {
        uint32_t mflags = (uint32_t)a4 & 0xfffff7ffu; /* режем MS_MOVE для vfs_mount при необходимости ниже */
        const char *type_arg;
        r = read_user_str512(p, a1, src, sizeof(src));
        if (r < 0)
            return r;
        r = read_user_str512(p, a2, tgt, sizeof(tgt));
        if (r < 0)
            return r;
        r = read_user_str512(p, a3, fstype, sizeof(fstype));
        if (r < 0)
            return r;
        r = read_user_str512(p, a5, data, sizeof(data));
        if (r < 0)
            return r;
        r = sys_make_absolute(p, tgt, atgt, sizeof(atgt));
        if (r < 0)
            return r;
        normalize_path(atgt);
        if (src[0] == '/' || src[0] == '.') {
            r = sys_make_absolute(p, src, asrc, sizeof(asrc));
            if (r < 0)
                return r;
            normalize_path(asrc);
        } else {
            strncpy(asrc, src, sizeof(asrc) - 1);
            asrc[sizeof(asrc) - 1] = 0;
        }
        if (a4 & MS_REMAP_L) {
            struct vfs_statfs vs;
            return vfs_statfs(atgt, &vs) == 0 ? 0 : -EINVAL;
        }
        if (a4 & MS_MOVE_L) {
            r = vfs_umount(asrc);
            if (r < 0)
                return r;
            return vfs_mount(asrc, atgt, fstype[0] ? fstype : NULL,
                             (uint32_t)a4, data[0] ? data : NULL);
        }
        if (a4 & MS_BIND_L) {
            return vfs_mount(asrc, atgt, NULL, (uint32_t)a4, NULL);
        }
        if (!fstype[0])
            return -EINVAL;
        /* tmpfs/ramfs: настоящий in-memory драйвер (vfs_tmpfs.c) */
        if (!strcmp(fstype, "tmpfs") || !strcmp(fstype, "ramfs")) {
            r = mount_ensure_dir(atgt);
            if (r < 0)
                return r;
            r = vfs_mount(asrc, atgt, fstype, mflags, data[0] ? data : NULL);
            return r;
        }
        /* proc/sysfs/devpts: драйвера нет - точка монтирования-каталог
           (proc-файлы отдаёт open-обработчик /proc/*) */
        if (!strcmp(fstype, "proc") || !strcmp(fstype, "sysfs") ||
            !strcmp(fstype, "devpts")) {
            return mount_ensure_dir(atgt);
        }
        return vfs_mount(asrc, atgt, fstype, (uint32_t)a4, data[0] ? data : NULL);
    }
    default:
        return -ENOSYS;
    }
}

/* ---------- unshare / setns ---------- */

int64_t sys_unshare(struct process *p, uint64_t flags)
{
    const uint64_t known = 0x00000100ull | 0x00000200ull | 0x00000400ull |
                           0x00000800ull | 0x00010000ull | 0x00020000ull |
                           0x00040000ull | 0x02000000ull | 0x04000000ull |
                           0x08000000ull | 0x10000000ull | 0x20000000ull |
                           0x40000000ull | 0x80000000ull;
    (void)p;
    if (flags == 0 || (flags & ~known))
        return -EINVAL;
    /* пространства имён не изолируем (один экземпляр ядра): деградация = успех */
    return 0;
}

int64_t sys_setns(struct process *p, uint64_t fd, uint64_t nstype)
{
    struct open_file_desc *ofd;
    (void)nstype;
    ofd = process_fd_get(p, (int)fd);
    if (!ofd)
        return -EBADF;
    return -EINVAL; /* fd пространств имён у нас нет */
}

/* ---------- sched affinity / getcpu / get_mempolicy ---------- */

static thread_t *affinity_target(struct process *p, thread_t *cur, uint64_t pid)
{
    thread_t *t;
    if (pid == 0)
        return cur;
    t = sched_get_by_tid(pid);
    if (t)
        return t;
    {
        struct process *pr = process_by_pid(pid);
        if (pr)
            return sched_get_by_tid(pr->pid);
    }
    (void)p;
    return NULL;
}

int64_t sys_sched_affinity(struct process *p, thread_t *cur, uint64_t nr,
                           uint64_t pid, uint64_t size, uint64_t mask_addr)
{
    thread_t *t = affinity_target(p, cur, pid);
    if (!t)
        return -ESRCH;
    if (nr == SYS_sched_setaffinity) {
        uint64_t m = 0;
        if (size < 8)
            return -EINVAL;
        if (sys_copy_from_user(p, &m, (const void *)(uintptr_t)mask_addr, 8) != 0)
            return -EFAULT;
        t->affinity = m;
        return 0;
    }
    /* getaffinity */
    if (size == 0)
        return -EINVAL;
    if (size > 4096)
        return -EINVAL;
    {
        uint8_t *buf = (uint8_t *)calloc(1, (size_t)size);
        uint64_t m = t->affinity ? t->affinity : ~0ull;
        int r;
        if (!buf)
            return -ENOMEM;
        memcpy(buf, &m, size < 8 ? size : 8);
        r = sys_copy_to_user(p, (void *)(uintptr_t)mask_addr, buf, (size_t)size);
        free(buf);
        return r != 0 ? r : 0;
    }
}

int64_t sys_getcpu(struct process *p, uint64_t cpu_addr, uint64_t node_addr,
                   uint64_t tcache_addr)
{
    uint32_t zero32 = 0;
    int r;
    if (cpu_addr) {
        r = sys_copy_to_user(p, (void *)(uintptr_t)cpu_addr, &zero32, 4);
        if (r != 0)
            return r;
    }
    if (node_addr) {
        r = sys_copy_to_user(p, (void *)(uintptr_t)node_addr, &zero32, 4);
        if (r != 0)
            return r;
    }
    if (tcache_addr) {
        uint8_t z[128];
        memset(z, 0, sizeof(z));
        r = sys_copy_to_user(p, (void *)(uintptr_t)tcache_addr, z, sizeof(z));
        if (r != 0)
            return r;
        /* getcpu_cache: tt_node в последних 4 байтах каждого 64-байтного блока — 0 уже верно */
    }
    return 0;
}

int64_t sys_get_mempolicy(struct process *p, uint64_t mode_addr,
                          uint64_t nodemask_addr, uint64_t maxnode,
                          uint64_t node, uint64_t flags)
{
    int32_t mode = 0; /* MPOL_DEFAULT */
    int r;
    if (flags & ~7ull)
        return -EINVAL;
    if (mode_addr) {
        r = sys_copy_to_user(p, (void *)(uintptr_t)mode_addr, &mode, 4);
        if (r != 0)
            return r;
    }
    if (nodemask_addr && maxnode > 0) {
        uint64_t bytes = (maxnode + 7) / 8;
        uint8_t *buf;
        if (bytes > 65536)
            return -EINVAL;
        buf = (uint8_t *)calloc(1, (size_t)bytes);
        if (!buf)
            return -ENOMEM;
        buf[0] = 0x01; /* единственный узел 0 */
        r = sys_copy_to_user(p, (void *)(uintptr_t)nodemask_addr, buf, (size_t)bytes);
        free(buf);
        if (r != 0)
            return r;
    }
    if ((flags & 1) && node) { /* MPOL_F_NODE: node — int* */
        uint32_t n0 = 0;
        r = sys_copy_to_user(p, (void *)(uintptr_t)node, &n0, 4);
        if (r != 0)
            return r;
    }
    return 0;
}

/* ---------- rseq, robust list, personality, mlock ---------- */

int64_t sys_rseq(struct process *p, thread_t *cur, uint64_t addr, uint64_t len,
                 uint64_t flags, uint64_t sig)
{
    uint32_t cpu_id = 0;
    uint64_t cs = 0;
    (void)sig;
    if (flags & ~1ull)
        return -EINVAL;
    if (len < 32)
        return -EINVAL;
    if (addr & 31)
        return -EINVAL;
    if (flags & 1) { /* UNREGISTER */
        if (addr != cur->rseq_addr)
            return -EINVAL;
        cur->rseq_addr = 0;
        cur->rseq_len = 0;
        cur->rseq_flags = 0;
        return 0;
    }
    if (cur->rseq_addr && cur->rseq_addr != addr)
        return -EBUSY;
    cur->rseq_addr = addr;
    cur->rseq_len = (uint32_t)len;
    cur->rseq_flags = (uint32_t)flags;
    if (sys_copy_to_user(p, (void *)(uintptr_t)addr, &cpu_id, 4) != 0)
        return -EFAULT;
    if (sys_copy_to_user(p, (void *)(uintptr_t)(addr + 8), &cs, 8) != 0)
        return -EFAULT;
    return 0;
}

int64_t sys_set_robust_list(struct process *p, thread_t *cur, uint64_t head,
                            uint64_t len)
{
    (void)p;
    if (len != 24)
        return -EINVAL;
    if (!head)
        return -EFAULT;
    cur->robust_head = head;
    return 0;
}

int64_t sys_get_robust_list(struct process *p, thread_t *cur, uint64_t pid,
                            uint64_t head_addr, uint64_t len_addr)
{
    thread_t *t = NULL;
    uint64_t head = 0;
    uint32_t len = 24;
    int r;
    if (pid == 0) {
        t = cur;
    } else {
        t = sched_get_by_tid(pid);
        if (!t) {
            struct process *pr = process_by_pid(pid);
            if (pr)
                t = sched_get_by_tid(pr->pid);
        }
        if (!t)
            return -ESRCH;
    }
    head = t->robust_head;
    r = sys_copy_to_user(p, (void *)(uintptr_t)head_addr, &head, 8);
    if (r != 0)
        return r;
    return sys_copy_to_user(p, (void *)(uintptr_t)len_addr, &len, 4);
}

int64_t sys_personality(struct process *p, uint64_t value)
{
    uint32_t prev = p->personality;
    if (value == 0xffffffffull || value == ~(uint64_t)0)
        return (int64_t)prev;
    if (value & ~0x7fffffffull)
        return -EINVAL;
    p->personality = (uint32_t)(value & 0x00ffffffull);
    return (int64_t)prev;
}

static int64_t mlock_range_check(struct process *p, uint64_t addr, uint64_t len)
{
    uint64_t a = addr & ~4095ull;
    uint64_t end = addr + len;
    if (len == 0)
        return -EINVAL;
    if (end < addr)
        return -ENOMEM;
    for (uint64_t va = a; va < end; va += 4096) {
        if (!process_translate(p, va))
            return -ENOMEM;
        if (va + 4096 < va)
            break;
    }
    return 0;
}

int64_t sys_mlock_family(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                         uint64_t a3)
{
    switch (nr) {
    case SYS_mlock:
        return mlock_range_check(p, a1, a2);
    case SYS_munlock:
        return a2 == 0 ? -EINVAL : 0;
    case SYS_mlockall:
        if (a1 & ~7ull)
            return -EINVAL;
        if (!(a1 & 3))
            return -EINVAL;
        return 0;
    case SYS_munlockall:
        return 0;
    case SYS_mlock2: /* (addr=a1, len=a2, flags=a3) */
        if (a3 & ~3ull)
            return -EINVAL;
        return mlock_range_check(p, a1, a2);
    case SYS_mbind: /* (addr, len, mode, ...) — только проверка */
        if (a2 == 0)
            return -EINVAL;
        return mlock_range_check(p, a1, a2);
    default:
        return -ENOSYS;
    }
}

/* ---------- futex_waitv / epoll_pwait2 ---------- */

int64_t sys_futex_waitv(struct process *p, thread_t *cur, uint64_t waiters_addr,
                        uint64_t nr_futexes, uint64_t flags,
                        uint64_t timeout_addr, uint64_t clockid)
{
    struct {
        uint64_t uaddr;
        uint64_t val;
        uint32_t flags;
        uint32_t resv;
    } *waiters;
    uint64_t deadline = 0;
    bool have_deadline = false;
    bool realtime;
    int r;
    if (nr_futexes == 0 || nr_futexes > 128)
        return -EINVAL;
    if (flags & ~0x100ull)
        return -EINVAL;
    realtime = (flags & 0x100) || clockid == 0;
    waiters = (void *)malloc((size_t)nr_futexes * 24);
    if (!waiters)
        return -ENOMEM;
    r = sys_copy_from_user(p, waiters, (const void *)(uintptr_t)waiters_addr,
                           (size_t)nr_futexes * 24);
    if (r != 0) {
        free(waiters);
        return r;
    }
    for (uint64_t i = 0; i < nr_futexes; i++) {
        if (waiters[i].flags & 1) { /* FUTEX_64 не поддерживаем */
            free(waiters);
            return -EINVAL;
        }
    }
    if (timeout_addr) {
        int64_t ts[2];
        uint64_t tns, cnow, mono_now = sched_get_time_ns();
        r = sys_copy_from_user(p, ts, (const void *)(uintptr_t)timeout_addr, 16);
        if (r != 0) {
            free(waiters);
            return r;
        }
        if (ts[1] < 0 || ts[1] >= 1000000000ll || ts[0] < 0) {
            free(waiters);
            return -EINVAL;
        }
        tns = ts_to_ns(ts);
        cnow = clock_now_ns(realtime ? 0 : 1);
        deadline = mono_now + (tns > cnow ? tns - cnow : 0);
        have_deadline = true;
    }
    /* первичная сверка значений */
    for (uint64_t i = 0; i < nr_futexes; i++) {
        uint32_t curval;
        if (sys_copy_from_user(p, &curval, (const void *)(uintptr_t)waiters[i].uaddr, 4) != 0) {
            free(waiters);
            return -EFAULT;
        }
        if (curval != (uint32_t)waiters[i].val) {
            free(waiters);
            return -EAGAIN;
        }
    }
    {
        uint64_t *addrs = (uint64_t *)malloc((size_t)nr_futexes * 8);
        void *handle;
        if (!addrs) {
            free(waiters);
            return -ENOMEM;
        }
        for (uint64_t i = 0; i < nr_futexes; i++)
            addrs[i] = waiters[i].uaddr;
        handle = futex_wait_attach(p, cur, addrs, (int)nr_futexes);
        free(addrs);
        if (!handle) {
            free(waiters);
            return -EFAULT;
        }
        /* повторная сверка после регистрации (гонка с wake) */
        for (uint64_t i = 0; i < nr_futexes; i++) {
            uint32_t curval;
            if (sys_copy_from_user(p, &curval, (const void *)(uintptr_t)waiters[i].uaddr, 4) != 0) {
                futex_wait_detach(handle);
                free(waiters);
                return -EFAULT;
            }
            if (curval != (uint32_t)waiters[i].val) {
                futex_wait_detach(handle);
                free(waiters);
                return -EAGAIN;
            }
        }
        for (;;) {
            uint64_t now = sched_get_time_ns();
            if (futex_wait_woken(handle)) {
                futex_wait_detach(handle);
                free(waiters);
                return 0;
            }
            if (have_deadline && now >= deadline) {
                futex_wait_detach(handle);
                free(waiters);
                return -ETIMEDOUT;
            }
            if (signal_interruptible(cur)) {
                futex_wait_detach(handle);
                free(waiters);
                return -EINTR;
            }
            sched_sleep_ms(5);
        }
    }
}

int64_t sys_epoll_pwait2(struct process *p, uint64_t epfd, uint64_t events,
                         uint64_t maxevents, uint64_t timeout_addr,
                         uint64_t sigmask)
{
    int64_t ms = -1;
    if (timeout_addr) {
        int64_t ts[2];
        int r = sys_copy_from_user(p, ts, (const void *)(uintptr_t)timeout_addr, 16);
        if (r != 0)
            return r;
        if (ts[1] < 0 || ts[1] >= 1000000000ll || ts[0] < 0)
            return -EINVAL;
        ms = ts[0] * 1000 + (ts[1] + 999999) / 1000000;
    }
    return sys_epoll_wait(p, epfd, events, maxevents, (uint64_t)ms, sigmask);
}
