#include <process/process.h>
#include <mm/pmm.h>
#include <mm/malloc.h>
#include <memory.h>
#include <string.h>
#include <errno.h>
#include <klog.h>

static struct process *g_all;
static struct process *g_zombies;

static uint64_t align_down(uint64_t v)
{
    return v & ~(PAGE_SIZE - 1);
}

static uint64_t align_up(uint64_t v)
{
    return (v + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
}

uint32_t process_prot_to_pte(uint32_t prot)
{
    uint32_t f = PTE_PRESENT | PTE_USER;
    if (prot & PROT_WRITE)
        f |= PTE_WRITABLE;
    if (!(prot & PROT_EXEC))
        f |= PTE_NX;
    return f;
}

static struct page_table *mm_create_pml4(uint64_t *phys_out)
{
    void *mem = pmm_alloc(1);
    if (!mem)
        return NULL;
    uint64_t phys = (uint64_t)(uintptr_t)mem;
    struct page_table *pt =
        (struct page_table *)(uintptr_t)(phys + pmm_get_hhdmoffset());
    memset(pt, 0, PAGE_SIZE);
    struct page_table *k = get_kernel_pml4();
    if (k)
        memcpy(&pt->data[256], &k->data[256], 256 * sizeof(uint64_t));
    *phys_out = phys;
    return pt;
}

static struct page_table *table_at(uint64_t phys)
{
    return (struct page_table *)(uintptr_t)(phys + pmm_get_hhdmoffset());
}

uint64_t process_translate(struct process *p, uint64_t va)
{
    if (!p || !p->pml4)
        return 0;
    uint64_t e = p->pml4->data[PML4_INDEX(va)];
    if (!(e & PTE_PRESENT))
        return 0;
    struct page_table *pdpt = table_at(PTE_ADDR(e));
    e = pdpt->data[PDPT_INDEX(va)];
    if (!(e & PTE_PRESENT))
        return 0;
    if (e & PTE_HUGE)
        return PTE_ADDR(e) | (va & 0x3FFFFFFFULL);
    struct page_table *pd = table_at(PTE_ADDR(e));
    e = pd->data[PD_INDEX(va)];
    if (!(e & PTE_PRESENT))
        return 0;
    if (e & PTE_HUGE)
        return PTE_ADDR(e) | (va & 0x1FFFFFULL);
    struct page_table *pt = table_at(PTE_ADDR(e));
    e = pt->data[PT_INDEX(va)];
    if (!(e & PTE_PRESENT))
        return 0;
    return PTE_ADDR(e) | (va & 0xFFFULL);
}

void *process_kva(struct process *p, uint64_t va)
{
    uint64_t phys = process_translate(p, va);
    if (!phys)
        return NULL;
    return (void *)(uintptr_t)(phys + pmm_get_hhdmoffset());
}

static uint64_t *leaf_entry(struct process *p, uint64_t va)
{
    uint64_t e = p->pml4->data[PML4_INDEX(va)];
    if (!(e & PTE_PRESENT))
        return NULL;
    struct page_table *pdpt = table_at(PTE_ADDR(e));
    e = pdpt->data[PDPT_INDEX(va)];
    if (!(e & PTE_PRESENT) || (e & PTE_HUGE))
        return NULL;
    struct page_table *pd = table_at(PTE_ADDR(e));
    e = pd->data[PD_INDEX(va)];
    if (!(e & PTE_PRESENT) || (e & PTE_HUGE))
        return NULL;
    struct page_table *pt = table_at(PTE_ADDR(e));
    return &pt->data[PT_INDEX(va)];
}

static struct vm_region *region_find(struct process *p, uint64_t va)
{
    for (struct vm_region *r = p->regions; r; r = r->next) {
        if (va >= r->start && va < r->end)
            return r;
    }
    return NULL;
}

int process_add_region(struct process *p, uint64_t start, uint64_t end,
                       uint32_t prot, uint32_t flags)
{
    if (!p || end <= start)
        return -EINVAL;
    struct vm_region *r = (struct vm_region *)malloc(sizeof(*r));
    if (!r)
        return -ENOMEM;
    r->start = start;
    r->end = end;
    r->prot = prot;
    r->flags = flags;
    r->next = p->regions;
    p->regions = r;
    return 0;
}

static void regions_trim(struct process *p, uint64_t start, uint64_t end)
{
    struct vm_region **pp = &p->regions;
    while (*pp) {
        struct vm_region *r = *pp;
        if (end <= r->start || start >= r->end) {
            pp = &r->next;
            continue;
        }
        if (start <= r->start && end >= r->end) {
            *pp = r->next;
            free(r);
            continue;
        }
        if (start <= r->start) {
            r->start = end;
            pp = &r->next;
            continue;
        }
        if (end >= r->end) {
            r->end = start;
            pp = &r->next;
            continue;
        }
        struct vm_region *right =
            (struct vm_region *)malloc(sizeof(*right));
        if (!right) {
            r->end = start;
            pp = &r->next;
            continue;
        }
        *right = *r;
        right->start = end;
        right->next = r->next;
        r->next = right;
        r->end = start;
        pp = &right->next;
    }
}

int process_unmap(struct process *p, uint64_t addr, uint64_t size)
{
    if (!p || !p->pml4 || size == 0)
        return -EINVAL;
    uint64_t start = align_down(addr);
    uint64_t end = align_up(addr + size);
    if (end < start)
        return -EINVAL;
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
        uint64_t phys = process_translate(p, va);
        uint64_t *leaf = leaf_entry(p, va);
        int present_huge = 0;
        if (!leaf) {
            struct vm_region *r = region_find(p, va);
            if (phys && r && !(r->flags & MAP_DEVICE))
                pmm_free((void *)(uintptr_t)phys, 1);
            present_huge = phys != 0;
            (void)present_huge;
            continue;
        }
        if (phys) {
            struct vm_region *r = region_find(p, va);
            if (r && !(r->flags & MAP_DEVICE))
                pmm_free((void *)(uintptr_t)phys, 1);
            else if (!r)
                pmm_free((void *)(uintptr_t)phys, 1);
        }
        *leaf = 0;
        __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
    }
    regions_trim(p, start, end);
    return 0;
}

static void regions_set_prot(struct process *p, uint64_t start, uint64_t end,
                             uint32_t prot)
{
    struct vm_region **pp = &p->regions;
    while (*pp) {
        struct vm_region *r = *pp;
        if (end <= r->start || start >= r->end) {
            pp = &r->next;
            continue;
        }
        if (start <= r->start && end >= r->end) {
            r->prot = prot;
            pp = &r->next;
            continue;
        }
        if (start <= r->start) {
            struct vm_region *right =
                (struct vm_region *)malloc(sizeof(*right));
            if (!right) {
                pp = &r->next;
                continue;
            }
            *right = *r;
            right->start = end;
            right->next = r->next;
            r->next = right;
            r->prot = prot;
            r->end = end;
            pp = &right->next;
            continue;
        }
        if (end >= r->end) {
            struct vm_region *right =
                (struct vm_region *)malloc(sizeof(*right));
            if (!right) {
                pp = &r->next;
                continue;
            }
            *right = *r;
            right->start = start;
            right->next = r->next;
            r->next = right;
            r->end = start;
            pp = &r->next;
            continue;
        }
        struct vm_region *mid = (struct vm_region *)malloc(sizeof(*mid));
        struct vm_region *right = (struct vm_region *)malloc(sizeof(*right));
        if (!mid || !right) {
            if (mid)
                free(mid);
            if (right)
                free(right);
            pp = &r->next;
            continue;
        }
        *mid = *r;
        *right = *r;
        mid->start = start;
        mid->end = end;
        mid->prot = prot;
        right->start = end;
        right->next = r->next;
        r->next = mid;
        mid->next = right;
        r->end = start;
        pp = &right->next;
    }
}

int process_mprotect(struct process *p, uint64_t addr, uint64_t size, uint32_t prot)
{
    if (!p || !p->pml4 || size == 0)
        return -EINVAL;
    uint64_t start = align_down(addr);
    uint64_t end = align_up(addr + size);
    uint32_t flags = process_prot_to_pte(prot);
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
        uint64_t *leaf = leaf_entry(p, va);
        if (!leaf || !(*leaf & PTE_PRESENT))
            return -ENOMEM;
        *leaf = PTE_SET_FLAGS(*leaf, flags);
        __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
    }
    regions_set_prot(p, start, end, prot);
    return 0;
}

uint64_t process_map_page_at(struct process *p, uint64_t va, uint32_t prot)
{
    if (!p || !p->pml4)
        return 0;
    void *mem = pmm_alloc(1);
    if (!mem)
        return 0;
    uint64_t phys = (uint64_t)(uintptr_t)mem;
    memset((void *)(uintptr_t)(phys + pmm_get_hhdmoffset()), 0, PAGE_SIZE);
    if (vmm_map_page(p->pml4, phys, va, process_prot_to_pte(prot)) != 0) {
        pmm_free(mem, 1);
        return 0;
    }
    return phys;
}

uint64_t process_anon_map(struct process *p, uint64_t addr, uint64_t size,
                          uint32_t prot, uint32_t flags)
{
    if (!p || !p->pml4 || size == 0)
        return 0;
    uint64_t start, end;
    if (flags & MAP_FIXED) {
        start = align_down(addr);
        end = align_up(addr + size);
        if (end > USER_VA_LIMIT + PAGE_SIZE)
            return 0;
        process_unmap(p, start, end - start);
    } else {
        uint64_t need = align_up(size);
        if (p->mmap_next < need + PAGE_SIZE)
            return 0;
        p->mmap_next -= need;
        start = p->mmap_next;
        end = start + need;
        addr = start;
        if (region_find(p, start))
            return 0;
    }
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
        if (!process_map_page_at(p, va, prot))
            return 0;
    }
    if (process_add_region(p, start, end, prot, flags | MAP_ANONYMOUS) != 0)
        return 0;
    return addr;
}

int process_brk(struct process *p, uint64_t addr)
{
    if (!p || !p->pml4)
        return -ENOMEM;
    if (addr == 0)
        return 0;
    if (!p->brk_start)
        p->brk_start = p->lib_next ? p->lib_next : PROCESS_LIB_BASE;
    uint64_t target = align_up(addr);
    uint64_t cur_end = align_up(p->brk_cur ? p->brk_cur : p->brk_start);
    if (target < align_up(p->brk_start))
        return -ENOMEM;
    if (target > cur_end) {
        for (uint64_t va = cur_end; va < target; va += PAGE_SIZE) {
            if (!process_map_page_at(p, va, PROT_READ | PROT_WRITE))
                return -ENOMEM;
        }
    } else if (target < cur_end) {
        for (uint64_t va = target; va < cur_end; va += PAGE_SIZE) {
            uint64_t phys = process_translate(p, va);
            uint64_t *leaf = leaf_entry(p, va);
            if (phys && leaf) {
                pmm_free((void *)(uintptr_t)phys, 1);
                *leaf = 0;
                __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
            }
        }
    }
    p->brk_cur = addr;
    return 0;
}

static void mm_free_tables(struct process *p)
{
    if (!p->pml4)
        return;
    for (int i = 0; i < 256; i++) {
        uint64_t e = p->pml4->data[i];
        if (!(e & PTE_PRESENT) || (e & PTE_HUGE))
            continue;
        uint64_t pdpt_phys = PTE_ADDR(e);
        struct page_table *pdpt = table_at(pdpt_phys);
        for (int j = 0; j < 512; j++) {
            uint64_t e2 = pdpt->data[j];
            if (!(e2 & PTE_PRESENT) || (e2 & PTE_HUGE))
                continue;
            uint64_t pd_phys = PTE_ADDR(e2);
            struct page_table *pd = table_at(pd_phys);
            for (int k = 0; k < 512; k++) {
                uint64_t e3 = pd->data[k];
                if (!(e3 & PTE_PRESENT) || (e3 & PTE_HUGE))
                    continue;
                pmm_free((void *)(uintptr_t)PTE_ADDR(e3), 1);
            }
            pmm_free((void *)(uintptr_t)pd_phys, 1);
        }
        pmm_free((void *)(uintptr_t)pdpt_phys, 1);
    }
    pmm_free((void *)(uintptr_t)p->pml4_phys, 1);
    p->pml4 = NULL;
    p->pml4_phys = 0;
}

static void mm_free_contents(struct process *p)
{
    if (!p->pml4)
        return;
    while (p->regions) {
        struct vm_region *r = p->regions;
        uint64_t rs = r->start;
        uint64_t re = r->end;
        if (process_unmap(p, rs, re - rs) != 0)
            break;
    }
    if (p->brk_start && p->brk_cur > p->brk_start) {
        uint64_t s = align_up(p->brk_start);
        uint64_t e = align_up(p->brk_cur);
        for (uint64_t va = s; va < e; va += PAGE_SIZE) {
            uint64_t phys = process_translate(p, va);
            uint64_t *leaf = leaf_entry(p, va);
            if (phys && leaf) {
                pmm_free((void *)(uintptr_t)phys, 1);
                *leaf = 0;
            }
        }
    }
    mm_free_tables(p);
}

static void regions_free_all(struct process *p)
{
    struct vm_region *r = p->regions;
    while (r) {
        struct vm_region *n = r->next;
        free(r);
        r = n;
    }
    p->regions = NULL;
}

static void mm_fresh(struct process *p)
{
    uint64_t phys = 0;
    p->pml4 = mm_create_pml4(&phys);
    p->pml4_phys = phys;
    p->mmap_next = PROCESS_MMAP_BASE;
    p->lib_next = PROCESS_LIB_BASE + 0x40000000ULL;
    p->brk_start = 0;
    p->brk_cur = 0;
    p->entry = 0;
    p->stack_top = 0;
}

void process_reset_mm(struct process *p)
{
    if (!p)
        return;
    mm_free_contents(p);
    regions_free_all(p);
    mm_fresh(p);
}

static void fds_free_all(struct process *p)
{
    if (!p->fds)
        return;
    for (int i = 0; i < PROCESS_MAX_FDS; i++) {
        if (p->fds[i])
            process_ofd_release(p->fds[i]);
    }
    free(p->fds);
    p->fds = NULL;
}

struct process *process_create(struct process *parent)
{
    struct process *p = (struct process *)calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    p->fds = (struct open_file_desc **)calloc(PROCESS_MAX_FDS, sizeof(void *));
    if (!p->fds) {
        free(p);
        return NULL;
    }
    mm_fresh(p);
    if (!p->pml4) {
        free(p->fds);
        free(p);
        return NULL;
    }
    if (parent) {
        p->parent = parent;
        p->ppid = parent->pid;
        p->cred = parent->cred;
        memcpy(p->cwd, parent->cwd, sizeof(p->cwd));
        p->child_next = parent->children;
        parent->children = p;
    } else {
        p->cred.uid = 0;
        p->cred.euid = 0;
        p->cred.gid = 0;
        p->cred.egid = 0;
        strcpy(p->cwd, "/");
    }
    p->next_all = g_all;
    g_all = p;
    return p;
}

void process_free_shell(struct process *p)
{
    if (!p)
        return;
    struct process **link = &g_all;
    while (*link && *link != p)
        link = &(*link)->next_all;
    if (*link)
        *link = p->next_all;
    if (p->parent) {
        struct process **cl = &p->parent->children;
        while (*cl && *cl != p)
            cl = &(*cl)->child_next;
        if (*cl)
            *cl = p->child_next;
    }
    struct process **zl = &g_zombies;
    while (*zl && *zl != p)
        zl = &(*zl)->next_zombie;
    if (*zl)
        *zl = p->next_zombie;
    for (struct process *c = p->children; c; c = c->child_next)
        c->parent = NULL;
    free(p);
}

static void destroy_contents(struct process *p)
{
    if (p->destroyed)
        return;
    p->destroyed = true;
    mm_free_contents(p);
    regions_free_all(p);
    fds_free_all(p);
}

struct process *process_current(void)
{
    thread_t *t = sched_get_current();
    return t ? t->process : NULL;
}

struct process *process_by_pid(uint64_t pid)
{
    if (!pid)
        return NULL;
    for (struct process *p = g_all; p; p = p->next_all) {
        if (p->pid == pid)
            return p;
    }
    return NULL;
}

void process_set_pid(struct process *p, uint64_t pid)
{
    if (p)
        p->pid = pid;
}

void process_list_foreach(void (*cb)(struct process *p, void *ctx), void *ctx)
{
    for (struct process *p = g_all; p; p = p->next_all)
        cb(p, ctx);
}

void process_init(void)
{
    g_all = NULL;
    g_zombies = NULL;
}

void process_apply_creds(struct process *p)
{
    if (p) {
        vfs_set_current_uid(p->cred.euid);
        vfs_set_current_gid(p->cred.egid);
    } else {
        vfs_set_current_uid(0);
        vfs_set_current_gid(0);
    }
}

void process_ofd_release(struct open_file_desc *ofd)
{
    if (!ofd)
        return;
    ofd->refcount--;
    if (ofd->refcount <= 0) {
        if (ofd->kind == OFD_KIND_VFS && ofd->vfd >= 0)
            vfs_close(ofd->vfd);
        free(ofd);
    }
}

int process_fd_install(struct process *p, struct open_file_desc *ofd)
{
    if (!p || !p->fds || !ofd)
        return -EINVAL;
    for (int i = 0; i < PROCESS_MAX_FDS; i++) {
        if (!p->fds[i]) {
            p->fds[i] = ofd;
            return i;
        }
    }
    return -EMFILE;
}

struct open_file_desc *process_fd_get(struct process *p, int fd)
{
    if (!p || !p->fds || fd < 0 || fd >= PROCESS_MAX_FDS)
        return NULL;
    return p->fds[fd];
}

int process_fd_close(struct process *p, int fd)
{
    struct open_file_desc *ofd = process_fd_get(p, fd);
    if (!ofd)
        return -EBADF;
    p->fds[fd] = NULL;
    process_ofd_release(ofd);
    return 0;
}

int process_fd_dup(struct process *p, int oldfd)
{
    struct open_file_desc *ofd = process_fd_get(p, oldfd);
    if (!ofd)
        return -EBADF;
    ofd->refcount++;
    int nfd = process_fd_install(p, ofd);
    if (nfd < 0) {
        ofd->refcount--;
        return nfd;
    }
    return nfd;
}

int process_fd_dup2(struct process *p, int oldfd, int newfd)
{
    if (oldfd == newfd)
        return process_fd_get(p, oldfd) ? newfd : -EBADF;
    struct open_file_desc *ofd = process_fd_get(p, oldfd);
    if (!ofd)
        return -EBADF;
    if (newfd < 0 || newfd >= PROCESS_MAX_FDS)
        return -EBADF;
    if (p->fds[newfd])
        process_fd_close(p, newfd);
    ofd->refcount++;
    p->fds[newfd] = ofd;
    return newfd;
}

int process_fd_open_vfs(struct process *p, const char *path, int flags, vfs_mode_t mode)
{
    int vfd = vfs_open(path, flags, mode);
    if (vfd < 0)
        return vfd;
    struct open_file_desc *ofd =
        (struct open_file_desc *)calloc(1, sizeof(*ofd));
    if (!ofd) {
        vfs_close(vfd);
        return -ENOMEM;
    }
    ofd->file = vfs_fd_file(vfd);
    ofd->vfd = vfd;
    ofd->flags = (uint32_t)flags;
    ofd->kind = OFD_KIND_VFS;
    ofd->refcount = 1;
    int fd = process_fd_install(p, ofd);
    if (fd < 0) {
        process_ofd_release(ofd);
        return fd;
    }
    return fd;
}

void process_setup_stdio(struct process *p)
{
    if (!p)
        return;
    for (int i = 0; i < 3; i++) {
        int fd = process_fd_open_vfs(p, "/dev/console", O_RDWR, 0);
        if (fd == i)
            continue;
        if (fd >= 0) {
            process_fd_dup2(p, fd, i);
            process_fd_close(p, fd);
        }
    }
}

static int copy_region_pages(struct process *parent, struct process *child,
                             struct vm_region *r)
{
    uint64_t size = r->end - r->start;
    if (r->flags & MAP_DEVICE) {
        if (process_add_region(child, r->start, r->end, r->prot, r->flags) != 0)
            return -ENOMEM;
        uint32_t pte = process_prot_to_pte(r->prot);
        for (uint64_t va = r->start; va < r->end; va += PAGE_SIZE) {
            uint64_t phys = process_translate(parent, va);
            if (!phys)
                continue;
            if (vmm_map_page(child->pml4, phys, va, pte) != 0)
                return -ENOMEM;
        }
        return 0;
    }
    uint64_t got = process_anon_map(child, r->start, size, r->prot,
                                    MAP_FIXED | (r->flags & MAP_ANONYMOUS));
    if (!got)
        return -ENOMEM;
    for (uint64_t va = r->start; va < r->end; va += PAGE_SIZE) {
        void *src = process_kva(parent, va);
        void *dst = process_kva(child, va);
        if (src && dst)
            memcpy(dst, src, PAGE_SIZE);
    }
    return 0;
}

int process_fork(struct process *parent, struct interrupt_frame *frame,
                 uint64_t *child_pid_out)
{
    if (!parent || !parent->pml4 || !frame)
        return -EINVAL;
    struct process *child = process_create(parent);
    if (!child)
        return -ENOMEM;
    for (struct vm_region *r = parent->regions; r; r = r->next) {
        if (copy_region_pages(parent, child, r) != 0) {
            destroy_contents(child);
            process_free_shell(child);
            return -ENOMEM;
        }
    }
    if (parent->brk_start && parent->brk_cur > parent->brk_start) {
        child->brk_start = parent->brk_start;
        child->brk_cur = parent->brk_cur;
        uint64_t s = align_up(parent->brk_start);
        uint64_t e = align_up(parent->brk_cur);
        for (uint64_t va = s; va < e; va += PAGE_SIZE) {
            void *src = process_kva(parent, va);
            if (!src)
                continue;
            if (process_translate(child, va)) {
                void *dst = process_kva(child, va);
                memcpy(dst, src, PAGE_SIZE);
                continue;
            }
            if (!process_map_page_at(child, va, PROT_READ | PROT_WRITE))
                continue;
            void *dst = process_kva(child, va);
            if (dst)
                memcpy(dst, src, PAGE_SIZE);
        }
    }
    child->mmap_next = parent->mmap_next;
    child->lib_next = parent->lib_next;
    child->entry = parent->entry;
    child->stack_top = parent->stack_top;
    memcpy(child->exepath, parent->exepath, sizeof(child->exepath));
    if (parent->fds) {
        for (int i = 0; i < PROCESS_MAX_FDS; i++) {
            struct open_file_desc *ofd = parent->fds[i];
            if (ofd) {
                ofd->refcount++;
                child->fds[i] = ofd;
            }
        }
    }
    thread_t *pt = sched_get_current();
    uint64_t fsb = pt ? pt->fs_base : 0;
    uint64_t tid = sched_spawn_user(child, frame->rip, frame->rsp, fsb);
    if (!tid) {
        destroy_contents(child);
        process_free_shell(child);
        return -ENOMEM;
    }
    thread_t *ct = sched_get_by_tid(tid);
    if (ct) {
        struct interrupt_frame *cf = ct->frame;
        if (cf) {
            cf->r15 = frame->r15;
            cf->r14 = frame->r14;
            cf->r13 = frame->r13;
            cf->r12 = frame->r12;
            cf->r11 = frame->r11;
            cf->r10 = frame->r10;
            cf->r9 = frame->r9;
            cf->r8 = frame->r8;
            cf->rbp = frame->rbp;
            cf->rdi = frame->rdi;
            cf->rsi = frame->rsi;
            cf->rdx = frame->rdx;
            cf->rcx = frame->rcx;
            cf->rbx = frame->rbx;
            cf->rax = 0;
            cf->rip = frame->rip;
            cf->cs = 0x1B;
            cf->rflags = frame->rflags ? frame->rflags : 0x202;
            cf->rsp = frame->rsp;
            cf->ss = 0x23;
        }
    }
    child->pid = tid;
    if (child_pid_out)
        *child_pid_out = tid;
    return 0;
}

void process_exit(struct process *p, int code)
{
    if (!p)
        return;
    p->exit_code = code;
    p->exited = true;
    if (p->thread_count <= 0) {
        p->next_zombie = g_zombies;
        g_zombies = p;
    }
}

void process_on_thread_exit(thread_t *t)
{
    if (!t || !t->process)
        return;
    struct process *p = t->process;
    if (p->thread_count > 0)
        p->thread_count--;
    if (p->thread_count == 0 && p->exited) {
        p->next_zombie = g_zombies;
        g_zombies = p;
    }
}

void process_reap_zombies(void)
{
    struct process **pp = &g_zombies;
    while (*pp) {
        struct process *p = *pp;
        if (p->pml4_phys && read_cr3() == p->pml4_phys) {
            pp = &p->next_zombie;
            continue;
        }
        *pp = p->next_zombie;
        p->next_zombie = NULL;
        destroy_contents(p);
        bool auto_free = !p->parent || p->parent->exited || p->parent->destroyed;
        if (auto_free)
            process_free_shell(p);
        else {
            p->next_zombie = g_zombies;
            g_zombies = p;
        }
    }
}

struct process *process_find_child(struct process *parent, uint64_t pid)
{
    if (!parent)
        return NULL;
    for (struct process *c = parent->children; c; c = c->child_next) {
        if (c->pid == pid)
            return c;
    }
    return NULL;
}

int process_child_wait(struct process *parent, uint64_t pid, int *code_out,
                       uint64_t *pid_out)
{
    struct process *c = NULL;
    if (pid == 0 || pid == (uint64_t)-1) {
        for (struct process *ch = parent ? parent->children : NULL; ch;
             ch = ch->child_next) {
            if (ch->exited) {
                c = ch;
                break;
            }
        }
        if (!c && parent && parent->children)
            return 0;
    } else {
        c = process_find_child(parent, pid);
        if (!c)
            return -ECHILD;
        if (!c->exited)
            return 0;
    }
    if (!c)
        return -ECHILD;
    if (code_out)
        *code_out = c->exit_code;
    if (pid_out)
        *pid_out = c->pid;
    destroy_contents(c);
    process_free_shell(c);
    return 1;
}
