/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - Linux ABI, уровень lx: io_uring (setup/enter/register,
 * кольца в общей памяти через mmap) и классический Linux AIO.
 * Поддерживаемые опкоды SQE: NOP, READV, WRITEV, FSYNC, SYNC_FILE_RANGE,
 * POLL_ADD (упрощённо), OPENAT, CLOSE, STATX, READ, WRITE, SENDMSG,
 * RECVMSG, SEND, RECV. Остальное — CQE с -EOPNOTSUPP.
 */
#include <syscall/syscall.h>
#include <process/process.h>
#include <scheduler/scheduler.h>
#include <fs/vfs.h>
#include <mm/malloc.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

int64_t map_place(struct process *p, uint64_t addr, uint64_t need,
                  uint64_t flags, uint64_t *va_out);

#define IORING_OFF_SQ_RING_L 0ull
#define IORING_OFF_CQ_RING_L 0x8000000ull
#define IORING_OFF_SQES_L 0x10000000ull

#define SQ_RING_ARRAY_OFF 64u
#define CQ_RING_CQES_OFF 64u
#define IOURING_MAX_ENTRIES_L 32768u

struct iouring_poll {
    int32_t fd;
    uint16_t events;
    uint64_t user_data;
    struct iouring_poll *next;
};

struct iouring_obj {
    uint32_t sq_entries;
    uint32_t cq_entries;
    uint64_t sq_ring_phys;
    uint32_t sq_ring_pages;
    uint64_t cq_ring_phys;
    uint32_t cq_ring_pages;
    uint64_t sqes_phys;
    uint32_t sqes_pages;
    int32_t eventfd_fd;
    struct process *owner;
    struct iouring_poll *polls;
};

static uint64_t hhdm_base(void)
{
    return pmm_get_hhdmoffset();
}

static uint8_t *kptr(uint64_t phys)
{
    return (uint8_t *)(uintptr_t)(phys + hhdm_base());
}

static uint32_t pow2_round_up(uint32_t v)
{
    uint32_t r = 8;
    while (r < v)
        r <<= 1;
    return r;
}

static uint32_t pages_for(uint64_t bytes)
{
    return (uint32_t)((bytes + 4095) / 4096);
}

static uint64_t alloc_zero_pages(uint32_t npages)
{
    void *m = pmm_alloc(npages);
    uint64_t phys;
    if (!m)
        return 0;
    phys = (uint64_t)(uintptr_t)m;
    memset(kptr(phys), 0, (size_t)npages * 4096);
    return phys;
}

/* ---------- setup ---------- */

int64_t sys_io_uring_setup(struct process *p, uint64_t entries, uint64_t params_addr)
{
    uint8_t params[120];
    struct iouring_obj *o;
    struct open_file_desc *ofd;
    uint32_t sq_entries, cq_entries, pflags;
    int fd;
    memset(params, 0, sizeof(params));
    if (entries == 0 || entries > IOURING_MAX_ENTRIES_L)
        return -EINVAL;
    if (sys_copy_from_user(p, params, (const void *)(uintptr_t)params_addr, 120) != 0)
        return -EFAULT;
    pflags = *(uint32_t *)(params + 8);
    if (pflags & ~0x1ffu)
        return -EINVAL;
    sq_entries = pow2_round_up((uint32_t)entries);
    if (pflags & 8) { /* IORING_SETUP_CQSIZE */
        uint32_t want = *(uint32_t *)(params + 4);
        if (want == 0 || want > IOURING_MAX_ENTRIES_L * 2)
            return -EINVAL;
        cq_entries = pow2_round_up(want);
    } else {
        cq_entries = sq_entries * 2;
    }
    o = (struct iouring_obj *)calloc(1, sizeof(*o));
    if (!o)
        return -ENOMEM;
    o->sq_entries = sq_entries;
    o->cq_entries = cq_entries;
    o->eventfd_fd = -1;
    o->owner = p;
    o->sq_ring_pages = pages_for(SQ_RING_ARRAY_OFF + (uint64_t)sq_entries * 4);
    o->cq_ring_pages = pages_for(CQ_RING_CQES_OFF + (uint64_t)cq_entries * 16);
    o->sqes_pages = pages_for((uint64_t)sq_entries * 64);
    o->sq_ring_phys = alloc_zero_pages(o->sq_ring_pages);
    o->cq_ring_phys = alloc_zero_pages(o->cq_ring_pages);
    o->sqes_phys = alloc_zero_pages(o->sqes_pages);
    if (!o->sq_ring_phys || !o->cq_ring_phys || !o->sqes_phys) {
        if (o->sq_ring_phys)
            pmm_free((void *)(uintptr_t)o->sq_ring_phys, o->sq_ring_pages);
        if (o->cq_ring_phys)
            pmm_free((void *)(uintptr_t)o->cq_ring_phys, o->cq_ring_pages);
        if (o->sqes_phys)
            pmm_free((void *)(uintptr_t)o->sqes_phys, o->sqes_pages);
        free(o);
        return -ENOMEM;
    }
    /* заголовки колец */
    {
        uint8_t *sq = kptr(o->sq_ring_phys);
        uint8_t *cq = kptr(o->cq_ring_phys);
        *(uint32_t *)(sq + 8) = sq_entries - 1;  /* ring_mask */
        *(uint32_t *)(sq + 12) = sq_entries;     /* ring_entries */
        *(uint32_t *)(cq + 8) = cq_entries - 1;
        *(uint32_t *)(cq + 12) = cq_entries;
        for (uint32_t i = 0; i < sq_entries; i++)
            *(uint32_t *)(sq + SQ_RING_ARRAY_OFF + i * 4) = i;
    }
    /* params обратно пользователю */
    memset(params, 0, sizeof(params));
    *(uint32_t *)(params + 0) = sq_entries;
    *(uint32_t *)(params + 4) = cq_entries;
    *(uint32_t *)(params + 8) = pflags & ~0xe0u; /* была флаги; убираем неподдерживаемые биты режима */
    *(uint32_t *)(params + 20) = 0;              /* features */
    /* sq_off @40: head,tail,ring_mask,ring_entries,flags,droppings,array */
    *(uint32_t *)(params + 40 + 0) = 0;
    *(uint32_t *)(params + 40 + 4) = 4;
    *(uint32_t *)(params + 40 + 8) = 8;
    *(uint32_t *)(params + 40 + 12) = 12;
    *(uint32_t *)(params + 40 + 16) = 16;
    *(uint32_t *)(params + 40 + 20) = 20;
    *(uint64_t *)(params + 40 + 24) = SQ_RING_ARRAY_OFF;
    /* cq_off @80: head,tail,ring_mask,ring_entries,overflow_flush,cqes,resv[2] */
    *(uint32_t *)(params + 80 + 0) = 0;
    *(uint32_t *)(params + 80 + 4) = 4;
    *(uint32_t *)(params + 80 + 8) = 8;
    *(uint32_t *)(params + 80 + 12) = 12;
    *(uint64_t *)(params + 80 + 16) = 16;
    *(uint64_t *)(params + 80 + 24) = CQ_RING_CQES_OFF;
    if (sys_copy_to_user(p, (void *)(uintptr_t)params_addr, params, 120) != 0) {
        pmm_free((void *)(uintptr_t)o->sq_ring_phys, o->sq_ring_pages);
        pmm_free((void *)(uintptr_t)o->cq_ring_phys, o->cq_ring_pages);
        pmm_free((void *)(uintptr_t)o->sqes_phys, o->sqes_pages);
        free(o);
        return -EFAULT;
    }
    ofd = (struct open_file_desc *)calloc(1, sizeof(*ofd));
    if (!ofd) {
        pmm_free((void *)(uintptr_t)o->sq_ring_phys, o->sq_ring_pages);
        pmm_free((void *)(uintptr_t)o->cq_ring_phys, o->cq_ring_pages);
        pmm_free((void *)(uintptr_t)o->sqes_phys, o->sqes_pages);
        free(o);
        return -ENOMEM;
    }
    ofd->kind = OFD_KIND_IORING;
    ofd->vfd = -1;
    ofd->lwip_sock = -1;
    ofd->refcount = 1;
    ofd->flags = OFD_CLOEXEC;
    ofd->obj = o;
    fd = process_fd_install(p, ofd);
    if (fd < 0) {
        process_ofd_release(ofd);
        return fd;
    }
    return fd;
}

int64_t sys_mmap_iouring(struct process *p, struct open_file_desc *ofd,
                         uint64_t addr, uint64_t len, uint64_t prot,
                         uint64_t flags, uint64_t offset)
{
    struct iouring_obj *o = (struct iouring_obj *)ofd->obj;
    uint64_t base;
    uint32_t i;
    uint64_t need, va;
    uint32_t pte;
    int64_t r;
    if (!o)
        return -ENODEV;
    if (offset == IORING_OFF_SQ_RING_L)
        base = o->sq_ring_phys;
    else if (offset == IORING_OFF_CQ_RING_L)
        base = o->cq_ring_phys;
    else if (offset == IORING_OFF_SQES_L)
        base = o->sqes_phys;
    else
        return -EINVAL;
    need = (len + 4095) & ~4095ull;
    r = map_place(p, addr, need, flags, &va);
    if (r < 0)
        return r;
    pte = process_prot_to_pte((uint32_t)prot);
    for (i = 0; i * 4096ull < need; i++) {
        if (vmm_map_page(p->pml4, base + (uint64_t)i * 4096, va + (uint64_t)i * 4096, pte) != 0)
            return -ENOMEM;
    }
    if (process_add_region_ex(p, va, va + need, (uint32_t)prot,
                              (uint32_t)flags | REGION_SHARED_PAGES, NULL, offset) != 0)
        return -ENOMEM;
    return (int64_t)va;
}

void iouring_obj_release(void *obj)
{
    struct iouring_obj *o = (struct iouring_obj *)obj;
    if (!o)
        return;
    if (o->sq_ring_phys)
        pmm_free((void *)(uintptr_t)o->sq_ring_phys, o->sq_ring_pages);
    if (o->cq_ring_phys)
        pmm_free((void *)(uintptr_t)o->cq_ring_phys, o->cq_ring_pages);
    if (o->sqes_phys)
        pmm_free((void *)(uintptr_t)o->sqes_phys, o->sqes_pages);
    while (o->polls) {
        struct iouring_poll *pl = o->polls;
        o->polls = pl->next;
        free(pl);
    }
    free(o);
}

short iouring_poll_ofd(struct open_file_desc *ofd)
{
    struct iouring_obj *o = (struct iouring_obj *)ofd->obj;
    uint8_t *cq;
    if (!o)
        return 0x0008;
    cq = kptr(o->cq_ring_phys);
    return (*(volatile uint32_t *)(cq + 4) != *(volatile uint32_t *)(cq + 0)) ? 0x0001 : 0;
}

/* ---------- enter: обработка SQE ---------- */

static void cq_push(struct iouring_obj *o, uint64_t user_data, int64_t res)
{
    uint8_t *cq = kptr(o->cq_ring_phys);
    volatile uint32_t *tail = (volatile uint32_t *)(cq + 4);
    uint32_t idx = *tail & (o->cq_entries - 1);
    uint8_t *cqe = cq + CQ_RING_CQES_OFF + (size_t)idx * 16;
    *(uint64_t *)(cqe + 0) = user_data;
    *(int32_t *)(cqe + 8) = (int32_t)res;
    *(uint32_t *)(cqe + 12) = 0;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *tail = *tail + 1;
}

static uint32_t cq_pending(struct iouring_obj *o)
{
    uint8_t *cq = kptr(o->cq_ring_phys);
    return *(volatile uint32_t *)(cq + 4) - *(volatile uint32_t *)(cq + 0);
}

static int64_t iouring_rw(struct process *p, const uint8_t *sqe, bool write)
{
    int32_t fd = *(const int32_t *)(sqe + 4);
    uint64_t off = *(const uint64_t *)(sqe + 8);
    uint64_t addr = *(const uint64_t *)(sqe + 16);
    uint32_t len = *(const uint32_t *)(sqe + 24);
    uint8_t sflags = sqe[1];
    struct open_file_desc *ofd;
    if (sflags & 1) /* IOSQE_FIXED_FILE */
        return -EBADF;
    ofd = process_fd_get(p, fd);
    if (!ofd)
        return -EBADF;
    if (write)
        return ofd_write_kernel(p, ofd, (const void *)(uintptr_t)addr, len,
                                off == (uint64_t)-1 ? -1 : (int64_t)off);
    return ofd_read_kernel(p, ofd, (void *)(uintptr_t)addr, len,
                           off == (uint64_t)-1 ? -1 : (int64_t)off);
}

static int64_t iouring_rw_v(struct process *p, const uint8_t *sqe, bool write)
{
    int32_t fd = *(const int32_t *)(sqe + 4);
    uint64_t off = *(const uint64_t *)(sqe + 8);
    uint64_t iov_addr = *(const uint64_t *)(sqe + 16);
    uint32_t nr = *(const uint32_t *)(sqe + 24);
    struct open_file_desc *ofd;
    uint64_t *iov;
    int64_t done = 0;
    uint64_t cur_off = off;
    if (sqe[1] & 1)
        return -EBADF;
    if (nr == 0 || nr > 1024)
        return -EINVAL;
    ofd = process_fd_get(p, fd);
    if (!ofd)
        return -EBADF;
    iov = (uint64_t *)malloc((size_t)nr * 16);
    if (!iov)
        return -ENOMEM;
    if (sys_copy_from_user(p, iov, (const void *)(uintptr_t)iov_addr, (size_t)nr * 16) != 0) {
        free(iov);
        return -EFAULT;
    }
    for (uint32_t i = 0; i < nr; i++) {
        uint64_t baddr = iov[i * 2];
        uint64_t blen = iov[i * 2 + 1];
        int64_t r;
        if (blen == 0)
            continue;
        if (write)
            r = ofd_write_kernel(p, ofd, (const void *)(uintptr_t)baddr, blen,
                                 off == (uint64_t)-1 ? -1 : (int64_t)cur_off);
        else
            r = ofd_read_kernel(p, ofd, (void *)(uintptr_t)baddr, blen,
                                off == (uint64_t)-1 ? -1 : (int64_t)cur_off);
        if (r < 0) {
            free(iov);
            return done ? done : r;
        }
        done += r;
        if (off != (uint64_t)-1)
            cur_off += (uint64_t)r;
        if ((uint64_t)r < blen)
            break;
    }
    free(iov);
    return done;
}

static void normalize_simple(char *path)
{
    char tmp[512];
    char *parts[64];
    int n = 0;
    char *cur = tmp;
    size_t len = strlen(path);
    if (len >= sizeof(tmp))
        len = sizeof(tmp) - 1;
    memcpy(tmp, path, len);
    tmp[len] = 0;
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

static int64_t iouring_openat(struct process *p, const uint8_t *sqe)
{
    int32_t dirfd = *(const int32_t *)(sqe + 4);
    uint64_t path_addr = *(const uint64_t *)(sqe + 16);
    uint32_t oflags = *(const uint32_t *)(sqe + 28);
    uint16_t mode16 = *(const uint16_t *)(sqe + 40);
    char rel[512];
    char abspath[512];
    int r;
    r = sys_strncpy_from_user(p, rel, (const void *)(uintptr_t)path_addr, sizeof(rel));
    if (r < 0)
        return r;
    if (rel[0] == '/') {
        strncpy(abspath, rel, sizeof(abspath) - 1);
    } else if (dirfd == -100) {
        r = sys_make_absolute(p, rel, abspath, sizeof(abspath));
        if (r < 0)
            return r;
    } else {
        struct open_file_desc *dofd = process_fd_get(p, dirfd);
        if (!dofd)
            return -EBADF;
        if (!dofd->path[0])
            return -ENOTDIR;
        snprintf(abspath, sizeof(abspath), "%s/%s", dofd->path, rel);
    }
    abspath[sizeof(abspath) - 1] = 0;
    normalize_simple(abspath);
    return sys_open_abs(p, abspath, oflags, mode16);
}

static int64_t process_sqe(struct process *p, struct iouring_obj *o, const uint8_t *sqe,
                           bool *completed)
{
    uint8_t op = sqe[0];
    int32_t fd = *(const int32_t *)(sqe + 4);
    if (completed)
        *completed = true;
    switch (op) {
    case 0: /* NOP */
        return 0;
    case 22: /* READ */
        return iouring_rw(p, sqe, false);
    case 23: /* WRITE */
        return iouring_rw(p, sqe, true);
    case 1: /* READV */
        return iouring_rw_v(p, sqe, false);
    case 2: /* WRITEV */
        return iouring_rw_v(p, sqe, true);
    case 3: { /* FSYNC */
        struct open_file_desc *ofd = process_fd_get(p, fd);
        if (!ofd)
            return -EBADF;
        if (ofd->kind == OFD_KIND_VFS)
            return vfs_fsync(ofd->vfd);
        return 0;
    }
    case 8: { /* SYNC_FILE_RANGE */
        struct open_file_desc *ofd = process_fd_get(p, fd);
        if (!ofd)
            return -EBADF;
        if (ofd->kind == OFD_KIND_VFS)
            return vfs_fsync(ofd->vfd);
        return 0;
    }
    case 19: /* CLOSE */
        return process_fd_close(p, fd);
    case 18: /* OPENAT */
        return iouring_openat(p, sqe);
    case 21: { /* STATX: dirfd=fd, path=@16, buf=off@8, mask=len@24, flags=rw_flags@28 */
        uint64_t path_addr = *(const uint64_t *)(sqe + 16);
        uint64_t buf_addr = *(const uint64_t *)(sqe + 8);
        uint32_t mask = *(const uint32_t *)(sqe + 24);
        uint32_t sflags = *(const uint32_t *)(sqe + 28);
        return sys_statx(p, (uint64_t)(int64_t)fd, path_addr, sflags, mask, buf_addr);
    }
    case 26: { /* SEND */
        uint64_t addr = *(const uint64_t *)(sqe + 16);
        uint32_t len = *(const uint32_t *)(sqe + 24);
        struct open_file_desc *ofd = process_fd_get(p, fd);
        if (!ofd)
            return -EBADF;
        if (ofd->kind == OFD_KIND_UNXSOCK)
            return unix_write_ofd(ofd, (const void *)(uintptr_t)addr, len);
        if (ofd->kind == OFD_KIND_SOCKET)
            return sock_write_ofd(ofd, (const void *)(uintptr_t)addr, len);
        return -EOPNOTSUPP;
    }
    case 27: { /* RECV */
        uint64_t addr = *(const uint64_t *)(sqe + 16);
        uint32_t len = *(const uint32_t *)(sqe + 24);
        struct open_file_desc *ofd = process_fd_get(p, fd);
        if (!ofd)
            return -EBADF;
        if (ofd->kind == OFD_KIND_UNXSOCK)
            return unix_read_ofd(ofd, (void *)(uintptr_t)addr, len);
        if (ofd->kind == OFD_KIND_SOCKET)
            return sock_read_ofd(ofd, (void *)(uintptr_t)addr, len);
        return -EOPNOTSUPP;
    }
    case 9: { /* SENDMSG */
        uint64_t addr = *(const uint64_t *)(sqe + 16);
        uint32_t mflags = *(const uint32_t *)(sqe + 28);
        return sys_sendmsg(p, (uint64_t)(int64_t)fd, addr, mflags);
    }
    case 10: { /* RECVMSG */
        uint64_t addr = *(const uint64_t *)(sqe + 16);
        uint32_t mflags = *(const uint32_t *)(sqe + 28);
        return sys_recvmsg(p, (uint64_t)(int64_t)fd, addr, mflags);
    }
    case 6: { /* POLL_ADD: ставим в очередь ожидания, CQE придёт по готовности */
        uint16_t events = *(const uint16_t *)(sqe + 28);
        struct open_file_desc *ofd = process_fd_get(p, fd);
        struct iouring_poll *pl;
        if (!ofd)
            return -EBADF;
        if (!events)
            return -EINVAL;
        pl = (struct iouring_poll *)calloc(1, sizeof(*pl));
        if (!pl)
            return -ENOMEM;
        pl->fd = fd;
        pl->events = events;
        pl->user_data = *(const uint64_t *)(sqe + 32);
        pl->next = o->polls;
        o->polls = pl;
        if (completed)
            *completed = false;
        return 0;
    }
    case 7: { /* POLL_REMOVE: addr = user_data целевого запроса */
        uint64_t target = *(const uint64_t *)(sqe + 16);
        struct iouring_poll **pp = &o->polls;
        while (*pp) {
            if ((*pp)->user_data == target) {
                struct iouring_poll *dead = *pp;
                *pp = dead->next;
                cq_push(o, dead->user_data, -125 /* ECANCELED */);
                free(dead);
                return 0;
            }
            pp = &(*pp)->next;
        }
        return -ENOENT;
    }
    default:
        return -EOPNOTSUPP;
    }
}

static void iouring_check_polls(struct process *p, struct iouring_obj *o)
{
    struct iouring_poll **pp = &o->polls;
    while (*pp) {
        struct iouring_poll *pl = *pp;
        bool bad = false;
        short rev = fd_poll_raw_pub(p, pl->fd, pl->events, &bad);
        if (bad) {
            *pp = pl->next;
            cq_push(o, pl->user_data, -EBADF);
            free(pl);
        } else if (rev & pl->events) {
            *pp = pl->next;
            cq_push(o, pl->user_data, rev);
            free(pl);
        } else {
            pp = &pl->next;
        }
    }
}

int64_t sys_io_uring_enter(struct process *p, uint64_t fd, uint64_t to_submit,
                           uint64_t min_complete, uint64_t flags,
                           uint64_t sig_addr)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct iouring_obj *o;
    thread_t *cur = sched_get_current();
    int64_t submitted = 0;
    bool getevents;
    (void)sig_addr;
    if (!ofd || ofd->kind != OFD_KIND_IORING)
        return -EBADF;
    if (flags & ~0x1full)
        return -EINVAL;
    o = (struct iouring_obj *)ofd->obj;
    if (!o)
        return -ENODEV;
    getevents = (flags & 1) != 0; /* IORING_ENTER_GETEVENTS */
    for (;;) {
        uint8_t *sq = kptr(o->sq_ring_phys);
        volatile uint32_t *sq_head = (volatile uint32_t *)(sq + 0);
        volatile uint32_t *sq_tail = (volatile uint32_t *)(sq + 4);
        volatile uint32_t *sq_array = (volatile uint32_t *)(sq + SQ_RING_ARRAY_OFF);
        uint32_t head = *sq_head;
        uint32_t tail = *sq_tail;
        uint64_t processed = 0;
        while (head != tail) {
            uint32_t idx = sq_array[head & (o->sq_entries - 1)];
            const uint8_t *sqe = kptr(o->sqes_phys) + (size_t)idx * 64;
            uint64_t user_data = *(const uint64_t *)(sqe + 32);
            bool completed = true;
            int64_t res = process_sqe(p, o, sqe, &completed);
            if (completed)
                cq_push(o, user_data, res);
            head++;
            processed++;
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        *sq_head = head;
        submitted += (int64_t)processed;
        if (o->eventfd_fd >= 0 && processed > 0) {
            struct open_file_desc *efd = process_fd_get(p, o->eventfd_fd);
            if (efd && efd->kind == OFD_KIND_EVENTFD) {
                uint64_t one = 1;
                eventfd_write_ofd(efd, &one, 8);
            }
        }
        iouring_check_polls(p, o);
        if (!getevents)
            break;
        if (cq_pending(o) >= min_complete)
            break;
        if (min_complete == 0)
            break;
        if (signal_interruptible(cur))
            return submitted > 0 ? submitted : -EINTR;
        sched_sleep_ms(5);
    }
    (void)to_submit;
    return submitted;
}

int64_t sys_io_uring_register(struct process *p, uint64_t fd, uint64_t opcode,
                              uint64_t arg_addr, uint64_t nr_args)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    struct iouring_obj *o;
    if (!ofd || ofd->kind != OFD_KIND_IORING)
        return -EBADF;
    o = (struct iouring_obj *)ofd->obj;
    if (!o)
        return -ENODEV;
    switch (opcode) {
    case 0: /* REGISTER_BUFFERS: принимаем, но FIXED-буферы не используем */
    case 1: /* UNREGISTER_BUFFERS */
    case 2: /* REGISTER_FILES */
    case 3: /* UNREGISTER_FILES */
    case 6: /* FILES_UPDATE */
        return 0;
    case 4: { /* REGISTER_EVENTFD */
        int32_t efd;
        struct open_file_desc *eofd;
        if (sys_copy_from_user(p, &efd, (const void *)(uintptr_t)arg_addr, 4) != 0)
            return -EFAULT;
        eofd = process_fd_get(p, efd);
        if (!eofd || eofd->kind != OFD_KIND_EVENTFD)
            return -EINVAL;
        o->eventfd_fd = efd;
        return 0;
    }
    case 5: /* UNREGISTER_EVENTFD */
        o->eventfd_fd = -1;
        return 0;
    case 8: { /* REGISTER_PROBE */
        static const uint8_t supported[] = {0, 1, 2, 3, 6, 7, 8, 9, 10, 18, 19, 21, 22, 23, 26, 27};
        uint8_t probe[264];
        memset(probe, 0, sizeof(probe));
        probe[0] = 28; /* last_op */
        probe[1] = 32; /* ops_len */
        for (size_t i = 0; i < sizeof(supported); i++)
            *(uint32_t *)(probe + 8 + i * 8) = supported[i];
        (void)nr_args;
        return sys_copy_to_user(p, (void *)(uintptr_t)arg_addr, probe, sizeof(probe));
    }
    default:
        return -EINVAL;
    }
}

/* ---------- классический AIO ---------- */

struct aio_event_node {
    uint64_t data;
    uint64_t iocb;
    int64_t res;
    struct aio_event_node *next;
};

struct aio_ctx {
    uint32_t magic;
    struct aio_event_node *head;
    struct aio_event_node *tail;
};

#define AIO_MAGIC 0x5544A10Cu

static struct aio_ctx *aio_ctx_get(uint64_t ctx_addr)
{
    struct aio_ctx *c = (struct aio_ctx *)(uintptr_t)ctx_addr;
    if (!c || c->magic != AIO_MAGIC)
        return NULL;
    return c;
}

int64_t sys_io_setup(struct process *p, uint64_t nr_events, uint64_t ctx_addr)
{
    struct aio_ctx *c;
    uint64_t ptr;
    if (nr_events == 0 || nr_events > 65536)
        return -EINVAL;
    c = (struct aio_ctx *)calloc(1, sizeof(*c));
    if (!c)
        return -ENOMEM;
    c->magic = AIO_MAGIC;
    ptr = (uint64_t)(uintptr_t)c;
    if (sys_copy_to_user(p, (void *)(uintptr_t)ctx_addr, &ptr, 8) != 0) {
        free(c);
        return -EFAULT;
    }
    return 0;
}

int64_t sys_io_destroy(struct process *p, uint64_t ctx_addr)
{
    struct aio_ctx *c;
    (void)p;
    c = aio_ctx_get(ctx_addr);
    if (!c)
        return -EINVAL;
    while (c->head) {
        struct aio_event_node *e = c->head;
        c->head = e->next;
        free(e);
    }
    c->magic = 0;
    free(c);
    return 0;
}

int64_t sys_io_submit(struct process *p, uint64_t ctx_addr, uint64_t nr,
                      uint64_t iocb_addr)
{
    struct aio_ctx *c = aio_ctx_get(ctx_addr);
    uint64_t *ptrs;
    uint64_t done = 0;
    if (!c)
        return -EINVAL;
    if (nr == 0)
        return 0;
    if (nr > 1024)
        return -EINVAL;
    ptrs = (uint64_t *)malloc((size_t)nr * 8);
    if (!ptrs)
        return -ENOMEM;
    if (sys_copy_from_user(p, ptrs, (const void *)(uintptr_t)iocb_addr, (size_t)nr * 8) != 0) {
        free(ptrs);
        return -EFAULT;
    }
    for (uint64_t i = 0; i < nr; i++) {
        uint8_t iocb[64];
        uint32_t opcode;
        int32_t fd;
        uint64_t buf, nbytes, offset, data;
        struct open_file_desc *ofd;
        struct aio_event_node *e;
        int64_t res;
        if (sys_copy_from_user(p, iocb, (const void *)(uintptr_t)ptrs[i], 64) != 0) {
            free(ptrs);
            return done ? (int64_t)done : -EFAULT;
        }
        data = *(uint64_t *)(iocb + 0);
        opcode = *(uint32_t *)(iocb + 8);
        fd = *(int32_t *)(iocb + 16);
        buf = *(uint64_t *)(iocb + 24);
        nbytes = *(uint64_t *)(iocb + 32);
        offset = *(uint64_t *)(iocb + 40);
        ofd = process_fd_get(p, fd);
        if (!ofd) {
            res = -EBADF;
        } else if (opcode == 0) { /* IOCB_CMD_PREAD */
            res = ofd_read_kernel(p, ofd, (void *)(uintptr_t)buf, nbytes, (int64_t)offset);
        } else if (opcode == 1) { /* IOCB_CMD_PWRITE */
            res = ofd_write_kernel(p, ofd, (const void *)(uintptr_t)buf, nbytes, (int64_t)offset);
        } else if (opcode == 2 || opcode == 3) { /* FSYNC/FDSYNC */
            res = ofd->kind == OFD_KIND_VFS ? vfs_fsync(ofd->vfd) : 0;
        } else if (opcode == 5) { /* IOCB_CMD_POLL */
            res = 0;
        } else if (opcode == 6) { /* IOCB_CMD_NOOP */
            res = 0;
        } else if (opcode == 7 || opcode == 8) { /* PREADV/PWRITEV: buf=iovec*, nbytes=nr_segs */
            uint64_t *iov = (uint64_t *)malloc((size_t)(nbytes ? nbytes : 1) * 16);
            if (!iov || nbytes > 1024) {
                res = -EINVAL;
            } else if (sys_copy_from_user(p, iov, (const void *)(uintptr_t)buf,
                                          (size_t)nbytes * 16) != 0) {
                res = -EFAULT;
            } else {
                int64_t tot = 0;
                uint64_t coff = offset;
                res = 0;
                for (uint64_t vi = 0; vi < nbytes; vi++) {
                    int64_t r;
                    if (opcode == 7)
                        r = ofd_read_kernel(p, ofd, (void *)(uintptr_t)iov[vi * 2],
                                            iov[vi * 2 + 1], (int64_t)coff);
                    else
                        r = ofd_write_kernel(p, ofd, (const void *)(uintptr_t)iov[vi * 2],
                                             iov[vi * 2 + 1], (int64_t)coff);
                    if (r < 0) {
                        res = tot ? tot : r;
                        break;
                    }
                    tot += r;
                    coff += (uint64_t)r;
                }
                if (res == 0)
                    res = tot;
            }
            if (iov)
                free(iov);
        } else {
            res = -EINVAL;
        }
        e = (struct aio_event_node *)calloc(1, sizeof(*e));
        if (!e) {
            free(ptrs);
            return done ? (int64_t)done : -ENOMEM;
        }
        e->data = data;
        e->iocb = ptrs[i];
        e->res = res;
        if (c->tail)
            c->tail->next = e;
        else
            c->head = e;
        c->tail = e;
        done++;
    }
    free(ptrs);
    return (int64_t)done;
}

int64_t sys_io_getevents(struct process *p, uint64_t ctx_addr, uint64_t min_nr,
                         uint64_t nr, uint64_t events_addr, uint64_t timeout_addr)
{
    struct aio_ctx *c = aio_ctx_get(ctx_addr);
    thread_t *cur = sched_get_current();
    uint64_t deadline = 0;
    bool have_deadline = false;
    uint64_t avail = 0;
    uint64_t copied = 0;
    if (!c)
        return -EINVAL;
    if (nr == 0)
        return -EINVAL;
    if (timeout_addr) {
        int64_t ts[2];
        if (sys_copy_from_user(p, ts, (const void *)(uintptr_t)timeout_addr, 16) != 0)
            return -EFAULT;
        if (ts[1] < 0 || ts[1] >= 1000000000ll || ts[0] < 0)
            return -EINVAL;
        deadline = sched_get_time_ns() + (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
        have_deadline = true;
    }
    for (;;) {
        avail = 0;
        for (struct aio_event_node *e = c->head; e; e = e->next)
            avail++;
        if (avail >= min_nr)
            break;
        if (have_deadline && sched_get_time_ns() >= deadline) {
            if (avail == 0)
                return -ETIMEDOUT;
            break;
        }
        if (signal_interruptible(cur))
            return avail ? 0 : -EINTR;
        sched_sleep_ms(5);
    }
    {
        uint64_t want = avail < nr ? avail : nr;
        uint8_t *out = (uint8_t *)malloc((size_t)(want ? want : 1) * 32);
        if (!out)
            return -ENOMEM;
        memset(out, 0, (size_t)(want ? want : 1) * 32);
        while (copied < want) {
            struct aio_event_node *e = c->head;
            uint8_t *ev = out + copied * 32;
            *(uint64_t *)(ev + 0) = e->data;
            *(uint64_t *)(ev + 8) = e->iocb;
            *(int64_t *)(ev + 16) = e->res;
            *(int64_t *)(ev + 24) = 0;
            c->head = e->next;
            if (!c->head)
                c->tail = NULL;
            free(e);
            copied++;
        }
        if (sys_copy_to_user(p, (void *)(uintptr_t)events_addr, out, (size_t)copied * 32) != 0) {
            free(out);
            return -EFAULT;
        }
        free(out);
        return (int64_t)copied;
    }
}

int64_t sys_io_cancel(struct process *p, uint64_t ctx_addr, uint64_t iocb_addr,
                      uint64_t event_addr)
{
    struct aio_ctx *c;
    (void)p; (void)iocb_addr; (void)event_addr;
    c = aio_ctx_get(ctx_addr);
    if (!c)
        return -EINVAL;
    /* все операции выполняются синхронно в io_submit: отменять нечего */
    return -EAGAIN;
}
