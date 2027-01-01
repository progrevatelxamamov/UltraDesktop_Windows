/* POSIX-очереди сообщений: mq_open/mq_unlink/mq_timedsend/mq_timedreceive/
   mq_notify/mq_getsetattr.

   Очереди живут в ядре под именами вида "/name" (без общего VFS). Дескриптор -
   OFD_KIND_MQ, указывает на mq_desc (очередь + режим доступа). Таблица очередей и
   списки сообщений защищены спинлоком с запретом прерываний. Память - вне блокировки.
   Ожидание - опрос с sched_sleep_ms, с проверкой сигналов (EINTR) и абсолютного срока.
   Ограничения: права доступа проверяются только при mq_unlink (владелец/root);
   mq_notify: SIGEV_SIGNAL и SIGEV_NONE работают, SIGEV_THREAD - ENOSYS; уведомление
   отправляется при поступлении сообщения в пустую очередь, без учёта ожидающих. */

#include <syscall/syscall.h>
#include <process/process.h>
#include <scheduler/scheduler.h>
#include <fs/vfs.h>
#include <kpcontrol.h>
#include <mm/malloc.h>
#include <services/globaltimeservice.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <stddef.h>

#define MQ_NAME_MAX     255
#define MQ_PRIO_MAX     32768
#define MQ_MAXMSG_MAX   1024
#define MQ_MSGSIZE_MAX  8192
#define MQ_DEF_MAXMSG   10
#define MQ_DEF_MSGSIZE  8192

#define MQ_O_ACCMODE   3
#define MQ_O_WRONLY    1
#define MQ_O_CREAT     0100
#define MQ_O_EXCL      0200
#define MQ_O_CLOEXEC   02000000

#define MQ_SIGEV_SIGNAL 0
#define MQ_SIGEV_NONE   1
#define MQ_SIGEV_THREAD 2
#define MQ_SI_MESGQ    (-3)

/* struct mq_attr (x86_64): flags, maxmsg, msgsize, curmsgs; далее 4 резерва. */
struct mq_attr_u {
    int64_t flags, maxmsg, msgsize, curmsgs;
    int64_t pad[4];
};

struct mq_msg {
    struct mq_msg *next;
    uint32_t prio;
    size_t size;
    char data[];
};

struct mq_obj {
    struct mq_obj *next;
    char name[MQ_NAME_MAX + 2];
    uint32_t owner_uid;
    int unlinked;
    int refs;
    int64_t maxmsg, msgsize, count;
    struct mq_msg *head, *tail;
    int notify_active;
    uint64_t notify_pid;
    int notify_signo;
    int notify_type;
};

struct mq_desc {
    struct mq_obj *q;
    int acc; /* 0 - чтение, 1 - запись, 2 - чтение и запись */
};

static struct mq_obj *g_mq_list;
static kp_spinlock_t g_mq_lock;

static uint64_t mq_lock(void)
{
    uint64_t f = kp_irq_save_disable();
    while (__atomic_test_and_set(&g_mq_lock.locked, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
    return f;
}

static void mq_unlock(uint64_t f)
{
    __atomic_clear(&g_mq_lock.locked, __ATOMIC_RELEASE);
    kp_irq_restore(f);
}

static void mq_free_msgs(struct mq_msg *m)
{
    while (m) {
        struct mq_msg *nx = m->next;
        free(m);
        m = nx;
    }
}

/* Имя: ровно один ведущий '/', без других '/', длина 2..255. */
static int mq_read_name(struct process *p, uint64_t addr, char *out)
{
    size_t n = 0;
    if (!p)
        return -EFAULT;
    for (;;) {
        char c;
        if (n >= MQ_NAME_MAX + 1)
            return -ENAMETOOLONG;
        if (sys_copy_from_user(p, &c, (const void *)(uintptr_t)(addr + n), 1) != 0)
            return -EFAULT;
        if (c == 0)
            break;
        out[n++] = c;
    }
    out[n] = 0;
    if (n < 2 || out[0] != '/')
        return -EINVAL;
    for (size_t i = 1; i < n; i++)
        if (out[i] == '/')
            return -EINVAL;
    if (n > MQ_NAME_MAX)
        return -ENAMETOOLONG;
    return 0;
}

/* Таймаут CLOCK_REALTIME (абсолютный), адрес 0 - без срока. */
static int mq_read_deadline(struct process *p, uint64_t ts_addr, int *has, uint64_t *ms)
{
    int64_t ts[2];
    *has = 0;
    *ms = 0;
    if (!ts_addr)
        return 0;
    if (!p)
        return -EFAULT;
    if (sys_copy_from_user(p, ts, (const void *)(uintptr_t)ts_addr, 16) != 0)
        return -EFAULT;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL)
        return -EINVAL;
    *ms = (uint64_t)ts[0] * 1000ULL + (uint64_t)((ts[1] + 999999LL) / 1000000LL);
    *has = 1;
    return 0;
}

static int mq_wait_step(int has, uint64_t deadline_ms)
{
    thread_t *ct = sched_get_current();
    if (has && (uint64_t)time_get_realtime_epoch_ms() >= deadline_ms)
        return -ETIMEDOUT;
    if (ct && signal_interruptible(ct))
        return -EINTR;
    sched_sleep_ms(1);
    return 0;
}

static struct mq_desc *mq_ofd_desc(struct process *p, uint64_t fd, struct open_file_desc **out)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    if (!ofd || ofd->kind != OFD_KIND_MQ)
        return NULL;
    *out = ofd;
    return (struct mq_desc *)ofd->obj;
}

static void mq_notify_fire(struct mq_obj *q, uint64_t pid, int signo, int type)
{
    struct process *target;
    (void)q;
    if (type != MQ_SIGEV_SIGNAL)
        return;
    target = process_by_pid(pid);
    if (target)
        signal_send_to_process(target, signo, MQ_SI_MESGQ, 0, 0, 0);
}

int64_t sys_mq_open(struct process *p, uint64_t name_addr, uint64_t oflag, uint64_t mode,
                    uint64_t attr_addr)
{
    char name[MQ_NAME_MAX + 2];
    struct mq_attr_u at;
    struct mq_obj *q = NULL, *nq;
    struct mq_desc *d;
    struct open_file_desc *ofd;
    int acc = (int)(oflag & MQ_O_ACCMODE);
    int creat = (oflag & MQ_O_CREAT) != 0;
    int64_t maxmsg = MQ_DEF_MAXMSG, msgsize = MQ_DEF_MSGSIZE;
    int r, fd;
    (void)mode;

    if (acc == 3)
        return -EINVAL;
    r = mq_read_name(p, name_addr, name);
    if (r)
        return r;
    if (creat && attr_addr) {
        if (sys_copy_from_user(p, &at, (const void *)(uintptr_t)attr_addr, 32) != 0)
            return -EFAULT;
        maxmsg = at.maxmsg;
        msgsize = at.msgsize;
        if (maxmsg <= 0 || maxmsg > MQ_MAXMSG_MAX || msgsize <= 0 || msgsize > MQ_MSGSIZE_MAX)
            return -EINVAL;
    }

    /* Новый объект выделяем заранее, чтобы не делать malloc под блокировкой. */
    nq = (struct mq_obj *)calloc(1, sizeof(*nq));
    if (!nq)
        return -ENOMEM;
    memcpy(nq->name, name, sizeof(nq->name));
    nq->owner_uid = p ? (uint32_t)p->cred.euid : 0;
    nq->maxmsg = maxmsg;
    nq->msgsize = msgsize;

    {
        uint64_t f = mq_lock();
        struct mq_obj *it;
        for (it = g_mq_list; it; it = it->next)
            if (strcmp(it->name, name) == 0)
                break;
        if (it) {
            if (creat && (oflag & MQ_O_EXCL)) {
                mq_unlock(f);
                free(nq);
                return -EEXIST;
            }
            q = it;
            q->refs++;
            mq_unlock(f);
            free(nq);
        } else {
            if (!creat) {
                mq_unlock(f);
                free(nq);
                return -ENOENT;
            }
            nq->next = g_mq_list;
            g_mq_list = nq;
            nq->refs = 1;
            q = nq;
            mq_unlock(f);
        }
    }

    d = (struct mq_desc *)calloc(1, sizeof(*d));
    if (!d) {
        uint64_t f = mq_lock();
        q->refs--;
        mq_unlock(f);
        return -ENOMEM;
    }
    d->q = q;
    d->acc = acc;
    /* Ссылка на очередь взята выше; process_ofd_release вернёт её через mq_desc_release. */
    ofd = (struct open_file_desc *)calloc(1, sizeof(*ofd));
    if (!ofd) {
        free(d);
        uint64_t f = mq_lock();
        q->refs--;
        mq_unlock(f);
        return -ENOMEM;
    }
    ofd->kind = OFD_KIND_MQ;
    ofd->vfd = -1;
    ofd->lwip_sock = -1;
    ofd->refcount = 1;
    ofd->obj = d;
    if (oflag & O_NONBLOCK)
        ofd->flags |= O_NONBLOCK;
    if (oflag & MQ_O_CLOEXEC)
        ofd->flags |= OFD_CLOEXEC;
    fd = process_fd_install(p, ofd);
    if (fd < 0) {
        process_ofd_release(ofd);
        return fd;
    }
    return fd;
}

int64_t sys_mq_unlink(struct process *p, uint64_t name_addr)
{
    char name[MQ_NAME_MAX + 2];
    struct mq_obj *prev = NULL, *it, *victim = NULL;
    uint64_t f;
    int r = mq_read_name(p, name_addr, name);
    if (r)
        return r;
    f = mq_lock();
    for (it = g_mq_list; it; prev = it, it = it->next)
        if (strcmp(it->name, name) == 0)
            break;
    if (!it) {
        mq_unlock(f);
        return -ENOENT;
    }
    if (p && p->cred.euid != 0 && p->cred.euid != it->owner_uid) {
        mq_unlock(f);
        return -EACCES;
    }
    if (prev)
        prev->next = it->next;
    else
        g_mq_list = it->next;
    it->unlinked = 1;
    if (it->refs == 0)
        victim = it;
    mq_unlock(f);
    if (victim) {
        mq_free_msgs(victim->head);
        free(victim);
    }
    return 0;
}

/* Вызывается из process_ofd_release через extra_ofd_release. */
void mq_desc_release(void *obj)
{
    struct mq_desc *d = (struct mq_desc *)obj;
    struct mq_obj *victim = NULL;
    uint64_t f;
    if (!d)
        return;
    f = mq_lock();
    d->q->refs--;
    if (d->q->refs == 0 && d->q->unlinked)
        victim = d->q;
    mq_unlock(f);
    if (victim) {
        mq_free_msgs(victim->head);
        free(victim);
    }
    free(d);
}

/* Битовая маска готовности: 1 - чтение, 2 - запись. */
int mq_poll_mask(struct open_file_desc *ofd)
{
    struct mq_desc *d = (struct mq_desc *)ofd->obj;
    int m = 0;
    uint64_t f;
    if (!d)
        return 0;
    f = mq_lock();
    if (d->acc != MQ_O_WRONLY && d->q->count > 0)
        m |= 1;
    if (d->acc != 0 && d->q->count < d->q->maxmsg)
        m |= 2;
    mq_unlock(f);
    return m;
}

int64_t sys_mq_timedsend(struct process *p, uint64_t fd, uint64_t msg_addr, uint64_t len,
                         uint64_t prio, uint64_t abs_timeout)
{
    struct open_file_desc *ofd = NULL;
    struct mq_desc *d;
    struct mq_msg *m;
    struct mq_obj *q;
    int has = 0, nonblock;
    uint64_t dl = 0;
    int r;

    if (!p)
        return -EFAULT;
    d = mq_ofd_desc(p, fd, &ofd);
    if (!d || d->acc == 0)
        return -EBADF;
    if (prio >= MQ_PRIO_MAX)
        return -EINVAL;
    q = d->q;
    if ((int64_t)len > q->msgsize)
        return -EMSGSIZE;
    r = mq_read_deadline(p, abs_timeout, &has, &dl);
    if (r)
        return r;
    if (len && !sys_user_range_ok(p, msg_addr, len))
        return -EFAULT;
    m = (struct mq_msg *)malloc(sizeof(struct mq_msg) + (size_t)len);
    if (!m)
        return -ENOMEM;
    if (len && sys_copy_from_user(p, m->data, (const void *)(uintptr_t)msg_addr, (size_t)len) != 0) {
        free(m);
        return -EFAULT;
    }
    m->next = NULL;
    m->prio = (uint32_t)prio;
    m->size = (size_t)len;
    nonblock = (ofd->flags & O_NONBLOCK) != 0;

    for (;;) {
        uint64_t f = mq_lock();
        if (q->count < q->maxmsg) {
            struct mq_msg *prev = NULL, *cur = q->head;
            int was_empty = (q->count == 0);
            uint64_t npid = 0;
            int nsig = 0, ntype = 0, nfire = 0;
            /* По убыванию приоритета, внутри приоритета - FIFO. */
            while (cur && cur->prio >= m->prio) {
                prev = cur;
                cur = cur->next;
            }
            m->next = cur;
            if (prev)
                prev->next = m;
            else
                q->head = m;
            if (!cur)
                q->tail = m;
            q->count++;
            if (was_empty && q->notify_active) {
                nfire = 1;
                npid = q->notify_pid;
                nsig = q->notify_signo;
                ntype = q->notify_type;
                q->notify_active = 0;
            }
            mq_unlock(f);
            if (nfire)
                mq_notify_fire(q, npid, nsig, ntype);
            return 0;
        }
        mq_unlock(f);
        if (nonblock) {
            free(m);
            return -EAGAIN;
        }
        r = mq_wait_step(has, dl);
        if (r) {
            free(m);
            return r;
        }
    }
}

int64_t sys_mq_timedreceive(struct process *p, uint64_t fd, uint64_t msg_addr, uint64_t len,
                            uint64_t prio_addr, uint64_t abs_timeout)
{
    struct open_file_desc *ofd = NULL;
    struct mq_desc *d;
    struct mq_obj *q;
    int has = 0, nonblock;
    uint64_t dl = 0;
    int r;

    if (!p)
        return -EFAULT;
    d = mq_ofd_desc(p, fd, &ofd);
    if (!d || d->acc == 1)
        return -EBADF;
    q = d->q;
    if ((int64_t)len < q->msgsize)
        return -EMSGSIZE;
    r = mq_read_deadline(p, abs_timeout, &has, &dl);
    if (r)
        return r;
    if (len && !sys_user_range_ok(p, msg_addr, len))
        return -EFAULT;
    if (prio_addr && !sys_user_range_ok(p, prio_addr, 4))
        return -EFAULT;
    nonblock = (ofd->flags & O_NONBLOCK) != 0;

    for (;;) {
        uint64_t f = mq_lock();
        if (q->count > 0) {
            struct mq_msg *m = q->head;
            uint32_t pr;
            q->head = m->next;
            if (!q->head)
                q->tail = NULL;
            q->count--;
            mq_unlock(f);
            pr = m->prio;
            if (m->size > len) {
                free(m);
                return -EMSGSIZE;
            }
            if (m->size && sys_copy_to_user(p, (void *)(uintptr_t)msg_addr, m->data, m->size) != 0) {
                free(m);
                return -EFAULT;
            }
            if (prio_addr && sys_copy_to_user(p, (void *)(uintptr_t)prio_addr, &pr, 4) != 0) {
                free(m);
                return -EFAULT;
            }
            {
                int64_t n = (int64_t)m->size;
                free(m);
                return n;
            }
        }
        mq_unlock(f);
        if (nonblock)
            return -EAGAIN;
        r = mq_wait_step(has, dl);
        if (r)
            return r;
    }
}

int64_t sys_mq_notify(struct process *p, uint64_t fd, uint64_t sevp_addr)
{
    struct open_file_desc *ofd = NULL;
    struct mq_desc *d;
    struct mq_obj *q;
    uint64_t f;
    int64_t sev[2]; /* sigev_value (8), sigev_signo (4) + sigev_notify (4) */
    int32_t signo, ntype;
    if (!p)
        return -EFAULT;
    d = mq_ofd_desc(p, fd, &ofd);
    if (!d)
        return -EBADF;
    q = d->q;
    if (!sevp_addr) {
        f = mq_lock();
        if (q->notify_active && q->notify_pid == p->pid)
            q->notify_active = 0;
        mq_unlock(f);
        return 0;
    }
    if (sys_copy_from_user(p, sev, (const void *)(uintptr_t)sevp_addr, 16) != 0)
        return -EFAULT;
    memcpy(&signo, (uint8_t *)sev + 8, 4);
    memcpy(&ntype, (uint8_t *)sev + 12, 4);
    if (ntype == MQ_SIGEV_THREAD)
        return -ENOSYS;
    if (ntype != MQ_SIGEV_SIGNAL && ntype != MQ_SIGEV_NONE)
        return -EINVAL;
    if (ntype == MQ_SIGEV_SIGNAL && (signo < 1 || signo > 64))
        return -EINVAL;
    f = mq_lock();
    if (q->notify_active && q->notify_pid != p->pid) {
        mq_unlock(f);
        return -EBUSY;
    }
    q->notify_active = 1;
    q->notify_pid = p->pid;
    q->notify_signo = signo;
    q->notify_type = ntype;
    mq_unlock(f);
    return 0;
}

int64_t sys_mq_getsetattr(struct process *p, uint64_t fd, uint64_t newattr_addr,
                          uint64_t oldattr_addr)
{
    struct open_file_desc *ofd = NULL;
    struct mq_desc *d;
    struct mq_attr_u cur, nw;
    uint64_t f;
    if (!p)
        return -EFAULT;
    d = mq_ofd_desc(p, fd, &ofd);
    if (!d)
        return -EBADF;
    if (newattr_addr && sys_copy_from_user(p, &nw, (const void *)(uintptr_t)newattr_addr, 32) != 0)
        return -EFAULT;
    if (oldattr_addr) {
        memset(&cur, 0, sizeof(cur));
        f = mq_lock();
        cur.flags = (ofd->flags & O_NONBLOCK) ? O_NONBLOCK : 0;
        cur.maxmsg = d->q->maxmsg;
        cur.msgsize = d->q->msgsize;
        cur.curmsgs = d->q->count;
        mq_unlock(f);
        if (sys_copy_to_user(p, (void *)(uintptr_t)oldattr_addr, &cur, sizeof(cur)) != 0)
            return -EFAULT;
    }
    if (newattr_addr) {
        /* Меняется только O_NONBLOCK, остальные поля неизменяемы. */
        if (nw.flags & O_NONBLOCK)
            ofd->flags |= O_NONBLOCK;
        else
            ofd->flags &= ~(uint32_t)O_NONBLOCK;
    }
    return 0;
}
