/* SysV IPC: очереди сообщений (msgget/msgsnd/msgrcv/msgctl) и семафоры
   (semget/semop/semtimedop/semctl).

   Таблицы общие для всех процессов и защищены спинлоком с запретом прерываний.
   Память под сообщения выделяется и освобождается вне блокировки.
   Ожидание - опрос с уступкой процессора, с проверкой сигналов (EINTR) и срока.
   Ограничения: права чтения/записи между процессами не проверяются, управление
   (RMID/SET/SETVAL/SETALL) - только владелец, создатель или root. SEM_UNDO не ведётся. */

#include <syscall/syscall.h>
#include <process/process.h>
#include <scheduler/scheduler.h>
#include <kpcontrol.h>
#include <mm/malloc.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <stddef.h>

#define SV_IDX_BITS   7
#define SV_IDX_MASK   ((1 << SV_IDX_BITS) - 1)
#define SV_MAX_Q      32
#define SV_MAX_SETS   32
#define SV_SEMMSL     256
#define SV_SEMOPM     32
#define SV_SEMVMX     32767
#define SV_MSGMAX     8192
#define SV_MSGMNB_DEF 16384
#define SV_MSGMNB_MAX 65536

#define SV_IPC_CREAT    01000
#define SV_IPC_EXCL     02000
#define SV_IPC_NOWAIT   04000
#define SV_MSG_NOERROR  010000
#define SV_MSG_EXCEPT   020000
#define SV_IPC_RMID     0
#define SV_IPC_SET      1
#define SV_IPC_STAT     2
#define SV_GETPID       11
#define SV_GETVAL       12
#define SV_GETALL       13
#define SV_GETNCNT      14
#define SV_GETZCNT      15
#define SV_SETVAL       16
#define SV_SETALL       17

/* struct ipc_perm (x86_64, 48 Б): key@0 uid@4 gid@8 cuid@12 cgid@16 mode@20 seq@24 */
struct sv_perm {
    int32_t key;
    uint32_t uid, gid, cuid, cgid;
    uint16_t mode;
};

struct sv_msg {
    struct sv_msg *next;
    long type;
    size_t size;
    char data[];
};

struct sv_msgq {
    int used;
    uint32_t seq;
    struct sv_perm perm;
    uint64_t stime, rtime, ctime, cbytes, qnum, qbytes;
    int32_t lspid, lrpid;
    struct sv_msg *head, *tail;
};

struct sv_semset {
    int used;
    int nsems;
    uint32_t seq;
    struct sv_perm perm;
    uint64_t otime, ctime;
    uint16_t val[SV_SEMMSL];
    int32_t pid[SV_SEMMSL];
};

static struct sv_msgq g_q[SV_MAX_Q];
static struct sv_semset g_set[SV_MAX_SETS];
static kp_spinlock_t g_sv_lock;

static uint64_t sv_lock(void)
{
    uint64_t f = kp_irq_save_disable();
    while (__atomic_test_and_set(&g_sv_lock.locked, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");
    return f;
}

static void sv_unlock(uint64_t f)
{
    __atomic_clear(&g_sv_lock.locked, __ATOMIC_RELEASE);
    kp_irq_restore(f);
}

static uint64_t sv_now_sec(void)
{
    return sys_realtime_ns() / 1000000000ULL;
}

static int32_t sv_pid(struct process *p)
{
    return p ? (int32_t)p->pid : 0;
}

static uint32_t sv_euid(struct process *p)
{
    return p ? (uint32_t)p->cred.euid : 0;
}

static uint32_t sv_egid(struct process *p)
{
    return p ? (uint32_t)p->cred.egid : 0;
}

static int sv_owner_ok(struct process *p, const struct sv_perm *pm)
{
    uint32_t eu = sv_euid(p);
    return eu == 0 || eu == pm->uid || eu == pm->cuid;
}

static int64_t sv_make_id(uint32_t seq, int idx)
{
    return ((int64_t)(seq & 0xFFFFFFu) << SV_IDX_BITS) | idx;
}

/* Вызывается под блокировкой. id: младшие 7 бит - индекс, старшие - номер поколения. */
static int sv_find_q(int64_t id)
{
    int idx;
    if (id < 0)
        return -EINVAL;
    idx = (int)(id & SV_IDX_MASK);
    if (idx >= SV_MAX_Q)
        return -EINVAL;
    if (!g_q[idx].used)
        return -EIDRM;
    if (g_q[idx].seq != (uint32_t)(id >> SV_IDX_BITS))
        return -EIDRM;
    return idx;
}

static int sv_find_set(int64_t id)
{
    int idx;
    if (id < 0)
        return -EINVAL;
    idx = (int)(id & SV_IDX_MASK);
    if (idx >= SV_MAX_SETS)
        return -EINVAL;
    if (!g_set[idx].used)
        return -EIDRM;
    if (g_set[idx].seq != (uint32_t)(id >> SV_IDX_BITS))
        return -EIDRM;
    return idx;
}

/* Один шаг ожидания вне блокировки. EAGAIN по сроку, EINTR при сигнале. */
static int sv_wait_step(int has_deadline, uint64_t deadline_ms)
{
    thread_t *ct = sched_get_current();
    if (has_deadline && (sched_get_time_ns() / 1000000ULL) >= deadline_ms)
        return -EAGAIN;
    if (ct && signal_interruptible(ct))
        return -EINTR;
    sched_sleep_ms(1);
    return 0;
}

/* ------------------------------ очереди сообщений ------------------------------ */

static int64_t sv_msgget(struct process *p, int32_t key, int flg)
{
    int idx = -1;
    int64_t res;
    uint64_t now = sv_now_sec();
    uint64_t f = sv_lock();

    if (key != 0) {
        for (int i = 0; i < SV_MAX_Q; i++) {
            if (g_q[i].used && g_q[i].perm.key == key) {
                idx = i;
                break;
            }
        }
    }
    if (idx >= 0) {
        if ((flg & SV_IPC_CREAT) && (flg & SV_IPC_EXCL))
            res = -EEXIST;
        else
            res = sv_make_id(g_q[idx].seq, idx);
        sv_unlock(f);
        return res;
    }
    if (key != 0 && !(flg & SV_IPC_CREAT)) {
        sv_unlock(f);
        return -ENOENT;
    }
    for (int i = 0; i < SV_MAX_Q; i++) {
        if (!g_q[i].used) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        sv_unlock(f);
        return -ENOSPC;
    }
    {
        uint32_t sq = (g_q[idx].seq + 1) & 0xFFFFFFu;
        memset(&g_q[idx], 0, sizeof(g_q[idx]));
        g_q[idx].seq = sq;
    }
    g_q[idx].used = 1;
    g_q[idx].perm.key = key;
    g_q[idx].perm.uid = g_q[idx].perm.cuid = sv_euid(p);
    g_q[idx].perm.gid = g_q[idx].perm.cgid = sv_egid(p);
    g_q[idx].perm.mode = (uint16_t)(flg & 0777);
    g_q[idx].qbytes = SV_MSGMNB_DEF;
    g_q[idx].ctime = now;
    res = sv_make_id(g_q[idx].seq, idx);
    sv_unlock(f);
    return res;
}

static int64_t sv_msgsnd(struct process *p, int64_t id, uint64_t msgp, uint64_t msgsz, int flg)
{
    int64_t mtype;
    struct sv_msg *m;
    uint64_t now;

    if (!p)
        return -EFAULT;
    if (msgsz > SV_MSGMAX)
        return -EINVAL;
    if (sys_copy_from_user(p, &mtype, (const void *)(uintptr_t)msgp, 8) != 0)
        return -EFAULT;
    if (mtype <= 0)
        return -EINVAL;
    m = (struct sv_msg *)malloc(sizeof(struct sv_msg) + (size_t)msgsz);
    if (!m)
        return -ENOMEM;
    if (msgsz && sys_copy_from_user(p, m->data, (const void *)(uintptr_t)(msgp + 8),
                                    (size_t)msgsz) != 0) {
        free(m);
        return -EFAULT;
    }
    m->next = NULL;
    m->type = (long)mtype;
    m->size = (size_t)msgsz;
    now = sv_now_sec();

    for (;;) {
        uint64_t f = sv_lock();
        int idx = sv_find_q(id);
        struct sv_msgq *q;
        int r;
        if (idx < 0) {
            sv_unlock(f);
            free(m);
            return idx;
        }
        q = &g_q[idx];
        if (msgsz > q->qbytes) {
            sv_unlock(f);
            free(m);
            return -EINVAL;
        }
        if (q->cbytes + msgsz <= q->qbytes) {
            if (q->tail)
                q->tail->next = m;
            else
                q->head = m;
            q->tail = m;
            q->qnum++;
            q->cbytes += msgsz;
            q->stime = now;
            q->lspid = sv_pid(p);
            sv_unlock(f);
            return 0;
        }
        sv_unlock(f);
        if (flg & SV_IPC_NOWAIT) {
            free(m);
            return -EAGAIN;
        }
        r = sv_wait_step(0, 0);
        if (r) {
            free(m);
            return r;
        }
    }
}

static int64_t sv_msgrcv(struct process *p, int64_t id, uint64_t msgp, uint64_t msgsz,
                         int64_t msgtyp, int flg)
{
    uint64_t now;
    if (!p)
        return -EFAULT;
    if (msgtyp == INT64_MIN)
        return -EINVAL;
    now = sv_now_sec();

    for (;;) {
        uint64_t f = sv_lock();
        int idx = sv_find_q(id);
        struct sv_msgq *q;
        struct sv_msg *found = NULL, *found_prev = NULL, *prev = NULL, *it;
        size_t n;
        int64_t t;
        int r2;
        if (idx < 0) {
            sv_unlock(f);
            return idx;
        }
        q = &g_q[idx];
        for (it = q->head; it; prev = it, it = it->next) {
            int match;
            if (msgtyp == 0)
                match = 1;
            else if (msgtyp > 0)
                match = (flg & SV_MSG_EXCEPT) ? (it->type != msgtyp) : (it->type == msgtyp);
            else
                match = (it->type <= -msgtyp);
            if (!match)
                continue;
            if (msgtyp < 0) { /* самый младший тип, подходящий под условие */
                if (!found || it->type < found->type) {
                    found = it;
                    found_prev = prev;
                }
            } else {
                found = it;
                found_prev = prev;
                break;
            }
        }
        if (!found) {
            sv_unlock(f);
            if (flg & SV_IPC_NOWAIT)
                return -ENOMSG;
            r2 = sv_wait_step(0, 0);
            if (r2)
                return r2;
            continue;
        }
        if (found->size > msgsz && !(flg & SV_MSG_NOERROR)) {
            sv_unlock(f);
            return -E2BIG;
        }
        if (found_prev)
            found_prev->next = found->next;
        else
            q->head = found->next;
        if (q->tail == found)
            q->tail = found_prev;
        q->qnum--;
        q->cbytes -= found->size;
        q->rtime = now;
        q->lrpid = sv_pid(p);
        sv_unlock(f);

        /* Копирование в пользовательскую память - вне блокировки. */
        n = found->size < msgsz ? found->size : (size_t)msgsz;
        t = (int64_t)found->type;
        r2 = sys_copy_to_user(p, (void *)(uintptr_t)msgp, &t, 8);
        if (r2 == 0 && n)
            r2 = sys_copy_to_user(p, (void *)(uintptr_t)(msgp + 8), found->data, n);
        free(found);
        return r2 ? -EFAULT : (int64_t)n;
    }
}

static int64_t sv_msgctl(struct process *p, int64_t id, int cmd, uint64_t buf)
{
    uint8_t ds[120];
    uint64_t f;
    int idx;

    if (cmd == SV_IPC_STAT) {
        struct sv_msgq *q;
        f = sv_lock();
        idx = sv_find_q(id);
        if (idx < 0) {
            sv_unlock(f);
            return idx;
        }
        q = &g_q[idx];
        memset(ds, 0, sizeof(ds));
        memcpy(ds + 0, &q->perm.key, 4);
        memcpy(ds + 4, &q->perm.uid, 4);
        memcpy(ds + 8, &q->perm.gid, 4);
        memcpy(ds + 12, &q->perm.cuid, 4);
        memcpy(ds + 16, &q->perm.cgid, 4);
        memcpy(ds + 20, &q->perm.mode, 2);
        memcpy(ds + 24, &q->seq, 4);
        memcpy(ds + 48, &q->stime, 8);
        memcpy(ds + 64, &q->ctime, 8);
        memcpy(ds + 72, &q->cbytes, 8);
        memcpy(ds + 80, &q->qnum, 8);
        memcpy(ds + 88, &q->qbytes, 8);
        memcpy(ds + 96, &q->lspid, 4);
        memcpy(ds + 100, &q->lrpid, 4);
        memcpy(ds + 56, &q->rtime, 8);
        sv_unlock(f);
        if (!p)
            return -EFAULT;
        return sys_copy_to_user(p, (void *)(uintptr_t)buf, ds, sizeof(ds)) ? -EFAULT : 0;
    }

    if (cmd == SV_IPC_SET) {
        uint32_t uid, gid;
        uint16_t mode;
        uint64_t qb;
        struct sv_msgq *q;
        if (!p)
            return -EPERM;
        if (sys_copy_from_user(p, ds, (const void *)(uintptr_t)buf, sizeof(ds)) != 0)
            return -EFAULT;
        memcpy(&uid, ds + 4, 4);
        memcpy(&gid, ds + 8, 4);
        memcpy(&mode, ds + 20, 2);
        memcpy(&qb, ds + 88, 8);
        f = sv_lock();
        idx = sv_find_q(id);
        if (idx < 0) {
            sv_unlock(f);
            return idx;
        }
        q = &g_q[idx];
        if (!sv_owner_ok(p, &q->perm)) {
            sv_unlock(f);
            return -EPERM;
        }
        if (qb > SV_MSGMNB_MAX) {
            sv_unlock(f);
            return -EINVAL;
        }
        q->perm.uid = uid;
        q->perm.gid = gid;
        q->perm.mode = (uint16_t)(mode & 0777);
        q->qbytes = qb;
        q->ctime = sv_now_sec();
        sv_unlock(f);
        return 0;
    }

    if (cmd == SV_IPC_RMID) {
        struct sv_msg *list;
        f = sv_lock();
        idx = sv_find_q(id);
        if (idx < 0) {
            sv_unlock(f);
            return idx;
        }
        if (!sv_owner_ok(p, &g_q[idx].perm)) {
            sv_unlock(f);
            return -EPERM;
        }
        list = g_q[idx].head;
        g_q[idx].head = g_q[idx].tail = NULL;
        g_q[idx].qnum = g_q[idx].cbytes = 0;
        g_q[idx].used = 0;
        sv_unlock(f);
        while (list) {
            struct sv_msg *nx = list->next;
            free(list);
            list = nx;
        }
        return 0;
    }

    return -EINVAL;
}

/* ------------------------------ семафоры ------------------------------ */

static int64_t sv_semget(struct process *p, int32_t key, int nsems, int flg)
{
    int idx = -1;
    int64_t res;
    uint64_t now;
    uint32_t sq;

    if (nsems < 0 || nsems > SV_SEMMSL)
        return -EINVAL;
    now = sv_now_sec();
    uint64_t f = sv_lock();

    if (key != 0) {
        for (int i = 0; i < SV_MAX_SETS; i++) {
            if (g_set[i].used && g_set[i].perm.key == key) {
                idx = i;
                break;
            }
        }
    }
    if (idx >= 0) {
        if ((flg & SV_IPC_CREAT) && (flg & SV_IPC_EXCL))
            res = -EEXIST;
        else if (nsems > g_set[idx].nsems)
            res = -EINVAL;
        else
            res = sv_make_id(g_set[idx].seq, idx);
        sv_unlock(f);
        return res;
    }
    if (key != 0 && !(flg & SV_IPC_CREAT)) {
        sv_unlock(f);
        return -ENOENT;
    }
    if (nsems <= 0) {
        sv_unlock(f);
        return -EINVAL;
    }
    for (int i = 0; i < SV_MAX_SETS; i++) {
        if (!g_set[i].used) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        sv_unlock(f);
        return -ENOSPC;
    }
    sq = (g_set[idx].seq + 1) & 0xFFFFFFu;
    memset(&g_set[idx], 0, sizeof(g_set[idx]));
    g_set[idx].seq = sq;
    g_set[idx].used = 1;
    g_set[idx].nsems = nsems;
    g_set[idx].perm.key = key;
    g_set[idx].perm.uid = g_set[idx].perm.cuid = sv_euid(p);
    g_set[idx].perm.gid = g_set[idx].perm.cgid = sv_egid(p);
    g_set[idx].perm.mode = (uint16_t)(flg & 0777);
    g_set[idx].ctime = now;
    res = sv_make_id(g_set[idx].seq, idx);
    sv_unlock(f);
    return res;
}

/* sembuf: sem_num@0 (u16), sem_op@2 (s16), sem_flg@4 (s16); размер 6 Б. */
static int64_t sv_semop_common(struct process *p, int64_t id, uint64_t addr, uint64_t nops,
                               int has_deadline, uint64_t deadline_ms)
{
    uint8_t raw[SV_SEMOPM * 6];
    struct {
        uint16_t num;
        int16_t op;
        int16_t flg;
    } ops[SV_SEMOPM];
    uint64_t now = sv_now_sec();

    if (nops == 0 || nops > SV_SEMOPM)
        return -EINVAL;
    if (!p)
        return -EFAULT;
    if (sys_copy_from_user(p, raw, (const void *)(uintptr_t)addr, (size_t)nops * 6) != 0)
        return -EFAULT;
    for (uint64_t i = 0; i < nops; i++) {
        memcpy(&ops[i].num, raw + i * 6 + 0, 2);
        memcpy(&ops[i].op, raw + i * 6 + 2, 2);
        memcpy(&ops[i].flg, raw + i * 6 + 4, 2);
    }

    for (;;) {
        uint16_t tmp[SV_SEMMSL];
        uint64_t f = sv_lock();
        int idx = sv_find_set(id);
        struct sv_semset *s;
        int can = 1, nowait = 0;
        if (idx < 0) {
            sv_unlock(f);
            return idx;
        }
        s = &g_set[idx];
        for (uint64_t i = 0; i < nops; i++) {
            if (ops[i].num >= s->nsems) {
                sv_unlock(f);
                return -EFBIG;
            }
            if (ops[i].flg & SV_IPC_NOWAIT)
                nowait = 1;
        }
        /* Атомарность: проверяем и применяем на копии, в памяти коммитим только при успехе. */
        memcpy(tmp, s->val, sizeof(tmp));
        for (uint64_t i = 0; i < nops && can; i++) {
            int n = ops[i].num;
            int op = ops[i].op;
            int v = (int)tmp[n] + op;
            if (op > 0) {
                if (v > SV_SEMVMX)
                    can = 0;
                else
                    tmp[n] = (uint16_t)v;
            } else if (op < 0) {
                if (v < 0)
                    can = 0;
                else
                    tmp[n] = (uint16_t)v;
            } else {
                if (tmp[n] != 0)
                    can = 0;
            }
        }
        if (can) {
            memcpy(s->val, tmp, sizeof(tmp));
            for (uint64_t i = 0; i < nops; i++)
                s->pid[ops[i].num] = sv_pid(p);
            s->otime = now;
            sv_unlock(f);
            return 0;
        }
        sv_unlock(f);
        if (nowait)
            return -EAGAIN;
        {
            int r = sv_wait_step(has_deadline, deadline_ms);
            if (r)
                return r;
        }
    }
}

static int64_t sv_semctl(struct process *p, int64_t id, int semnum, int cmd, uint64_t arg)
{
    uint64_t f;
    int idx;

    if (cmd == SV_IPC_STAT) {
        uint8_t ds[88];
        struct sv_semset *s;
        f = sv_lock();
        idx = sv_find_set(id);
        if (idx < 0) {
            sv_unlock(f);
            return idx;
        }
        s = &g_set[idx];
        memset(ds, 0, sizeof(ds));
        memcpy(ds + 0, &s->perm.key, 4);
        memcpy(ds + 4, &s->perm.uid, 4);
        memcpy(ds + 8, &s->perm.gid, 4);
        memcpy(ds + 12, &s->perm.cuid, 4);
        memcpy(ds + 16, &s->perm.cgid, 4);
        memcpy(ds + 20, &s->perm.mode, 2);
        memcpy(ds + 24, &s->seq, 4);
        memcpy(ds + 48, &s->otime, 8);
        memcpy(ds + 56, &s->ctime, 8);
        memcpy(ds + 64, &s->nsems, 4);
        sv_unlock(f);
        if (!p)
            return -EFAULT;
        return sys_copy_to_user(p, (void *)(uintptr_t)arg, ds, sizeof(ds)) ? -EFAULT : 0;
    }

    if (cmd == SV_IPC_SET) {
        uint8_t in[48];
        uint32_t uid, gid;
        uint16_t mode;
        struct sv_semset *s;
        if (!p)
            return -EPERM;
        if (sys_copy_from_user(p, in, (const void *)(uintptr_t)arg, sizeof(in)) != 0)
            return -EFAULT;
        memcpy(&uid, in + 4, 4);
        memcpy(&gid, in + 8, 4);
        memcpy(&mode, in + 20, 2);
        f = sv_lock();
        idx = sv_find_set(id);
        if (idx < 0) {
            sv_unlock(f);
            return idx;
        }
        s = &g_set[idx];
        if (!sv_owner_ok(p, &s->perm)) {
            sv_unlock(f);
            return -EPERM;
        }
        s->perm.uid = uid;
        s->perm.gid = gid;
        s->perm.mode = (uint16_t)(mode & 0777);
        s->ctime = sv_now_sec();
        sv_unlock(f);
        return 0;
    }

    if (cmd == SV_IPC_RMID) {
        f = sv_lock();
        idx = sv_find_set(id);
        if (idx < 0) {
            sv_unlock(f);
            return idx;
        }
        if (!sv_owner_ok(p, &g_set[idx].perm)) {
            sv_unlock(f);
            return -EPERM;
        }
        g_set[idx].used = 0; /* ожидающие semop получат EIDRM на следующем шаге */
        sv_unlock(f);
        return 0;
    }

    if (cmd == SV_GETALL) {
        uint16_t snap[SV_SEMMSL];
        int n;
        f = sv_lock();
        idx = sv_find_set(id);
        if (idx < 0) {
            sv_unlock(f);
            return idx;
        }
        n = g_set[idx].nsems;
        memcpy(snap, g_set[idx].val, sizeof(snap));
        sv_unlock(f);
        if (!p)
            return -EFAULT;
        return sys_copy_to_user(p, (void *)(uintptr_t)arg, snap, (size_t)n * 2) ? -EFAULT : 0;
    }

    if (cmd == SV_SETALL) {
        uint16_t snap[SV_SEMMSL];
        int n;
        if (!p)
            return -EFAULT;
        f = sv_lock();
        idx = sv_find_set(id);
        sv_unlock(f);
        if (idx < 0)
            return idx;
        n = g_set[idx].nsems;
        if (sys_copy_from_user(p, snap, (const void *)(uintptr_t)arg, (size_t)n * 2) != 0)
            return -EFAULT;
        for (int i = 0; i < n; i++)
            if (snap[i] > SV_SEMVMX)
                return -ERANGE;
        f = sv_lock();
        idx = sv_find_set(id);
        if (idx < 0) {
            sv_unlock(f);
            return idx;
        }
        if (!sv_owner_ok(p, &g_set[idx].perm)) {
            sv_unlock(f);
            return -EPERM;
        }
        memcpy(g_set[idx].val, snap, (size_t)n * 2);
        for (int i = 0; i < n; i++)
            g_set[idx].pid[i] = sv_pid(p);
        g_set[idx].ctime = sv_now_sec();
        sv_unlock(f);
        return 0;
    }

    /* Поэлементные команды: semnum проверяется под блокировкой. */
    f = sv_lock();
    idx = sv_find_set(id);
    if (idx < 0) {
        sv_unlock(f);
        return idx;
    }
    if (semnum < 0 || semnum >= g_set[idx].nsems) {
        sv_unlock(f);
        return -EINVAL;
    }
    switch (cmd) {
    case SV_GETVAL: {
        int64_t v = g_set[idx].val[semnum];
        sv_unlock(f);
        return v;
    }
    case SV_GETPID: {
        int64_t v = g_set[idx].pid[semnum];
        sv_unlock(f);
        return v;
    }
    case SV_GETNCNT:
    case SV_GETZCNT:
        /* Счётчики ожидающих не ведутся. */
        sv_unlock(f);
        return 0;
    case SV_SETVAL: {
        int v = (int)arg;
        if (v < 0 || v > SV_SEMVMX) {
            sv_unlock(f);
            return -ERANGE;
        }
        if (!sv_owner_ok(p, &g_set[idx].perm)) {
            sv_unlock(f);
            return -EPERM;
        }
        g_set[idx].val[semnum] = (uint16_t)v;
        g_set[idx].pid[semnum] = sv_pid(p);
        g_set[idx].ctime = sv_now_sec();
        sv_unlock(f);
        return 0;
    }
    default:
        sv_unlock(f);
        return -EINVAL;
    }
}

/* Точка входа из диспетчера: msg*, sem*. */
int64_t sys_sysv_ipc(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3,
                     uint64_t a4, uint64_t a5)
{
    switch (nr) {
    case SYS_msgget:
        return sv_msgget(p, (int32_t)a1, (int)a2);
    case SYS_msgsnd:
        return sv_msgsnd(p, (int32_t)a1, a2, a3, (int)a4);
    case SYS_msgrcv:
        return sv_msgrcv(p, (int32_t)a1, a2, a3, (int64_t)a4, (int)a5);
    case SYS_msgctl:
        return sv_msgctl(p, (int32_t)a1, (int)a2, a3);
    case SYS_semget:
        return sv_semget(p, (int32_t)a1, (int)a2, (int)a3);
    case SYS_semop:
        return sv_semop_common(p, (int32_t)a1, a2, a3, 0, 0);
    case SYS_semtimedop: {
        /* timeout - относительный struct timespec; NULL - ждать без срока. */
        int64_t ts[2];
        uint64_t ms;
        if (!a4)
            return sv_semop_common(p, (int32_t)a1, a2, a3, 0, 0);
        if (!p)
            return -EFAULT;
        if (sys_copy_from_user(p, ts, (const void *)(uintptr_t)a4, 16) != 0)
            return -EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL)
            return -EINVAL;
        ms = (uint64_t)ts[0] * 1000ULL + (uint64_t)((ts[1] + 999999LL) / 1000000LL);
        return sv_semop_common(p, (int32_t)a1, a2, a3, 1,
                               (sched_get_time_ns() / 1000000ULL) + ms);
    }
    case SYS_semctl:
        return sv_semctl(p, (int32_t)a1, (int)a2, (int)a3, a4);
    default:
        return -ENOSYS;
    }
}
