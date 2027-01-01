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

static void region_aux_ref(struct vm_region *r)
{
    if (!r || !r->aux)
        return;
    if (r->flags & REGION_SHARED_PAGES)
        memfd_ref((struct memfd_obj *)r->aux);
    else
        file_map_ref((struct file_map_obj *)r->aux);
}

static void region_aux_unref(struct vm_region *r)
{
    if (!r || !r->aux)
        return;
    if (r->flags & REGION_SHARED_PAGES)
        memfd_unref((struct memfd_obj *)r->aux);
    else
        file_map_unref((struct file_map_obj *)r->aux);
    r->aux = NULL;
}

int process_add_region_ex(struct process *p, uint64_t start, uint64_t end,
                          uint32_t prot, uint32_t flags, void *aux,
                          uint64_t file_off)
{
    if (!p || end <= start)
        return -EINVAL;
    struct vm_region *r = (struct vm_region *)malloc(sizeof(*r));
    if (!r)
        return -ENOMEM;
    memset(r, 0, sizeof(*r));
    r->start = start;
    r->end = end;
    r->prot = prot;
    r->flags = flags;
    r->aux = aux;
    r->file_off = file_off;
    if (aux)
        region_aux_ref(r);
    r->next = p->regions;
    p->regions = r;
    return 0;
}

int process_add_region(struct process *p, uint64_t start, uint64_t end,
                       uint32_t prot, uint32_t flags)
{
    return process_add_region_ex(p, start, end, prot, flags, NULL, 0);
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
            region_aux_unref(r);
            free(r);
            continue;
        }
        if (start <= r->start) {
            r->file_off += end - r->start;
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
        right->file_off = r->file_off + (end - r->start);
        right->next = r->next;
        r->next = right;
        r->end = start;
        region_aux_ref(right);
        pp = &right->next;
    }
}

/* MAP_SHARED файловая область: записать страницы обратно в файл перед
   снятием (позицию общего vfd сохраняем/восстанавливаем). */
static void region_writeback(struct process *p, struct vm_region *r,
                             uint64_t va0, uint64_t va1)
{
    struct file_map_obj *fo;
    struct open_file_desc *ofd;
    uint64_t s, e;
    int64_t cur;
    if (!r->aux || (r->flags & REGION_SHARED_PAGES) ||
        !(r->flags & MAP_SHARED))
        return;
    fo = (struct file_map_obj *)r->aux;
    ofd = fo->ofd;
    if (!ofd || ofd->kind != OFD_KIND_VFS || ofd->vfd < 0)
        return;
    s = r->start > va0 ? r->start : va0;
    e = r->end < va1 ? r->end : va1;
    s &= ~(PAGE_SIZE - 1);
    cur = vfs_lseek(ofd->vfd, 0, SEEK_CUR);
    for (uint64_t va = s; va < e; va += PAGE_SIZE) {
        uint64_t foff = r->file_off + (va - r->start);
        uint64_t n = PAGE_SIZE;
        void *kva;
        if (foff >= fo->orig_size)
            continue;
        if (foff + n > fo->orig_size)
            n = fo->orig_size - foff;
        kva = process_kva(p, va);
        if (!kva)
            continue;
        vfs_lseek(ofd->vfd, (int64_t)foff, SEEK_SET);
        vfs_write(ofd->vfd, kva, (size_t)n);
    }
    if (cur >= 0)
        vfs_lseek(ofd->vfd, cur, SEEK_SET);
}

int process_unmap(struct process *p, uint64_t addr, uint64_t size)
{
    if (!p || !p->pml4 || size == 0)
        return -EINVAL;
    uint64_t start = align_down(addr);
    uint64_t end = align_up(addr + size);
    if (end < start)
        return -EINVAL;
    for (struct vm_region *r = p->regions; r; r = r->next)
        region_writeback(p, r, start, end);
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
        uint64_t phys = process_translate(p, va);
        uint64_t *leaf = leaf_entry(p, va);
        if (!leaf) {
            struct vm_region *r = region_find(p, va);
            if (phys && r && !(r->flags & MAP_DEVICE) &&
                !(r->flags & REGION_SHARED_PAGES))
                pmm_free((void *)(uintptr_t)phys, 1);
            continue;
        }
        if (phys) {
            struct vm_region *r = region_find(p, va);
            if (r && !(r->flags & MAP_DEVICE) &&
                !(r->flags & REGION_SHARED_PAGES))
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
            right->file_off = r->file_off + (end - r->start);
            right->next = r->next;
            r->next = right;
            r->prot = prot;
            r->end = end;
            region_aux_ref(right);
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
            right->file_off = r->file_off + (start - r->start);
            right->next = r->next;
            r->next = right;
            r->end = start;
            region_aux_ref(right);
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
        mid->file_off = r->file_off + (start - r->start);
        right->start = end;
        right->file_off = r->file_off + (end - r->start);
        right->next = r->next;
        r->next = mid;
        mid->next = right;
        r->end = start;
        region_aux_ref(mid);
        region_aux_ref(right);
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

extern void shm_on_region_free(struct process *p, struct vm_region *r);

static void regions_free_all(struct process *p)
{
    struct vm_region *r = p->regions;
    while (r) {
        struct vm_region *n = r->next;
        /* SysV SHM: процесс умирает с attach - снять его с сегмента. */
        shm_on_region_free(p, r);
        region_aux_unref(r);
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
    free(p->fd_cloexec);
    p->fd_cloexec = NULL;
}

struct process *process_create(struct process *parent)
{
    struct process *p = (struct process *)calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    p->fds = (struct open_file_desc **)calloc(PROCESS_MAX_FDS, sizeof(void *));
    p->fd_cloexec = (uint8_t *)calloc(PROCESS_MAX_FDS, 1);
    if (!p->fds || !p->fd_cloexec) {
        free(p->fds);
        free(p->fd_cloexec);
        free(p);
        return NULL;
    }
    /* Лимиты по умолчанию (номера как в Linux x86_64). */
    for (int r = 0; r < 16; r++) {
        p->rlim_cur[r] = ~0ULL;
        p->rlim_max[r] = ~0ULL;
    }
    p->rlim_cur[3] = 8ULL << 20;   /* RLIMIT_STACK */
    p->rlim_cur[4] = 0;            /* RLIMIT_CORE */
    p->rlim_cur[7] = PROCESS_MAX_FDS; /* RLIMIT_NOFILE */
    p->rlim_max[7] = PROCESS_MAX_FDS;
    mm_fresh(p);
    if (!p->pml4) {
        free(p->fds);
        free(p->fd_cloexec);
        free(p);
        return NULL;
    }
    if (parent) {
        p->parent = parent;
        p->ppid = parent->pid;
        p->pgid = parent->pgid;
        p->sid = parent->sid;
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
    if (p) {
        p->pid = pid;
        if (p->pgid == 0)
            p->pgid = pid;
        if (p->sid == 0)
            p->sid = pid;
    }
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
        else if (ofd->kind == OFD_KIND_SOCKET)
            socket_obj_release(ofd->lwip_sock);
        else if (ofd->kind == OFD_KIND_EPOLL)
            epoll_obj_release(ofd->obj);
        else if (ofd->kind == OFD_KIND_MEMFD)
            memfd_unref((struct memfd_obj *)ofd->obj);
        else if (ofd->kind == OFD_KIND_PIPE)
            pipe_obj_release(ofd->obj);
        else if (ofd->kind >= OFD_KIND_TIMERFD)
            extra_ofd_release(ofd->kind, ofd->obj);
        free(ofd);
    }
}

/* ------------------------------------------------------------------ */
/* memfd / shm_open: общие физические страницы между процессами        */
/* ------------------------------------------------------------------ */

#define MEMFD_SEAL_WRITE 0x8
#define MEMFD_SEAL_GROW 0x4
#define MEMFD_SEAL_SHRINK 0x2

static struct memfd_obj *g_shm_registry;

struct memfd_obj *memfd_create_obj(const char *name)
{
    struct memfd_obj *o =
        (struct memfd_obj *)calloc(1, sizeof(*o));
    if (!o)
        return NULL;
    o->refs = 1;
    if (name) {
        size_t n = strlen(name);
        if (n >= sizeof(o->name))
            n = sizeof(o->name) - 1;
        memcpy(o->name, name, n);
        o->name[n] = 0;
    }
    return o;
}

void memfd_ref(struct memfd_obj *o)
{
    if (o)
        o->refs++;
}

void memfd_unref(struct memfd_obj *o)
{
    if (!o)
        return;
    if (--o->refs > 0)
        return;
    for (uint32_t i = 0; i < o->npages; i++)
        if (o->pages && o->pages[i])
            pmm_free((void *)(uintptr_t)o->pages[i], 1);
    free(o->pages);
    free(o);
}

int memfd_ensure_obj(struct memfd_obj *o, uint64_t page_index)
{
    if (!o || page_index > (64ull << 20) / PAGE_SIZE)
        return -ENOMEM;
    if (page_index < o->npages && o->pages[page_index])
        return 0;
    uint32_t need = (uint32_t)page_index + 1;
    uint64_t *np = (uint64_t *)realloc(o->pages,
                                       (size_t)need * sizeof(uint64_t));
    if (!np)
        return -ENOMEM;
    for (uint32_t i = o->npages; i < need; i++)
        np[i] = 0;
    o->pages = np;
    o->npages = need;
    for (uint64_t i = 0; i <= page_index; i++) {
        if (!o->pages[i]) {
            void *mem = pmm_alloc(1);
            if (!mem)
                return -ENOMEM;
            o->pages[i] = (uint64_t)(uintptr_t)mem;
            memset((void *)(uintptr_t)(o->pages[i] + pmm_get_hhdmoffset()),
                   0, PAGE_SIZE);
        }
    }
    return 0;
}

int memfd_truncate_obj(struct memfd_obj *o, uint64_t size)
{
    if (!o)
        return -EINVAL;
    if (size < o->size && (o->seals & MEMFD_SEAL_SHRINK))
        return -EPERM;
    if (size > o->size && (o->seals & MEMFD_SEAL_GROW))
        return -EPERM;
    uint64_t keep_pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (size < o->size) {
        uint64_t tail = size & (PAGE_SIZE - 1);
        if (tail && keep_pages > 0 && o->pages) {
            uint64_t phys = o->pages[keep_pages - 1];
            if (phys)
                memset((void *)(uintptr_t)(phys + pmm_get_hhdmoffset()) +
                           tail,
                       0, PAGE_SIZE - tail);
        }
        for (uint32_t i = (uint32_t)keep_pages; i < o->npages; i++) {
            if (o->pages && o->pages[i]) {
                pmm_free((void *)(uintptr_t)o->pages[i], 1);
                o->pages[i] = 0;
            }
        }
        o->npages = (uint32_t)keep_pages;
    } else if (size > o->size && keep_pages > 0) {
        int r = memfd_ensure_obj(o, keep_pages - 1);
        if (r != 0)
            return r;
    }
    o->size = size;
    return 0;
}

int64_t memfd_pread_obj(struct memfd_obj *o, void *buf, uint64_t count,
                        uint64_t off)
{
    if (!o || !buf)
        return -EFAULT;
    if (off >= o->size)
        return 0;
    if (count > o->size - off)
        count = o->size - off;
    uint64_t done = 0;
    uint8_t *dst = (uint8_t *)buf;
    while (done < count) {
        uint64_t pos = off + done;
        uint64_t idx = pos / PAGE_SIZE;
        uint64_t within = pos % PAGE_SIZE;
        uint64_t chunk = PAGE_SIZE - within;
        uint64_t phys;
        if (chunk > count - done)
            chunk = count - done;
        if (idx >= o->npages || (phys = o->pages[idx]) == 0) {
            memset(dst + done, 0, (size_t)chunk);
        } else {
            memcpy(dst + done,
                   (void *)(uintptr_t)(phys + pmm_get_hhdmoffset() + within),
                   (size_t)chunk);
        }
        done += chunk;
    }
    return (int64_t)done;
}

int64_t memfd_pwrite_obj(struct memfd_obj *o, const void *buf, uint64_t count,
                         uint64_t off)
{
    if (!o || !buf)
        return -EFAULT;
    if (o->seals & MEMFD_SEAL_WRITE)
        return -EPERM;
    if (count == 0)
        return 0;
    uint64_t done = 0;
    const uint8_t *src = (const uint8_t *)buf;
    while (done < count) {
        uint64_t pos = off + done;
        uint64_t idx = pos / PAGE_SIZE;
        uint64_t within = pos % PAGE_SIZE;
        uint64_t chunk = PAGE_SIZE - within;
        int r;
        if (chunk > count - done)
            chunk = count - done;
        r = memfd_ensure_obj(o, idx);
        if (r != 0)
            return done ? (int64_t)done : r;
        memcpy((void *)(uintptr_t)(o->pages[idx] + pmm_get_hhdmoffset() +
                                    within),
               src + done, (size_t)chunk);
        done += chunk;
    }
    if (off + done > o->size)
        o->size = off + done;
    return (int64_t)done;
}

struct memfd_obj *shm_registry_get(const char *name, bool create)
{
    for (struct memfd_obj *o = g_shm_registry; o; o = o->next) {
        if (strcmp(o->name, name) == 0) {
            o->refs++;
            return o;
        }
    }
    if (!create)
        return NULL;
    struct memfd_obj *o = memfd_create_obj(name);
    if (!o)
        return NULL;
    o->refs++; /* ссылка реестра поверх возвращаемой */
    o->next = g_shm_registry;
    g_shm_registry = o;
    return o;
}

int shm_registry_remove(const char *name)
{
    struct memfd_obj **pp = &g_shm_registry;
    while (*pp) {
        if (strcmp((*pp)->name, name) == 0) {
            struct memfd_obj *o = *pp;
            *pp = o->next;
            o->next = NULL;
            memfd_unref(o); /* снять ссылку реестра */
            return 0;
        }
        pp = &(*pp)->next;
    }
    return -ENOENT;
}

void file_map_ref(struct file_map_obj *o)
{
    if (o)
        o->refs++;
}

void file_map_unref(struct file_map_obj *o)
{
    if (!o)
        return;
    if (--o->refs > 0)
        return;
    if (o->ofd)
        process_ofd_release(o->ofd);
    free(o);
}

int process_fd_install(struct process *p, struct open_file_desc *ofd)
{
    if (!p || !p->fds || !ofd)
        return -EINVAL;
    for (int i = 0; i < PROCESS_MAX_FDS; i++) {
        if (!p->fds[i]) {
            p->fds[i] = ofd;
            p->fd_cloexec[i] = (ofd->flags & OFD_CLOEXEC) ? 1 : 0;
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

/* ---- Блокировки записей (fcntl F_SETLK/F_GETLK) ---- */

#define PLOCK_MAX 256
#define PLOCK_INF INT64_MAX

struct plock_rec {
    bool used;
    char path[PROCESS_PATH_MAX];
    uint64_t owner;
    int type;
    int64_t start;
    int64_t end; /* не включая; PLOCK_INF = до конца файла */
};

static struct plock_rec g_plocks[PLOCK_MAX];

static bool plock_overlap(const struct plock_rec *l, int64_t s, int64_t e)
{
    return l->start < e && s < l->end;
}

/* Конфликт: другой владелец, пересекающийся диапазон, и хотя бы одна запись - на запись. */
bool process_lock_find_conflict(const char *path, uint64_t owner, int type,
                                int64_t start, int64_t end,
                                struct process_lock_info *out)
{
    for (int i = 0; i < PLOCK_MAX; i++) {
        const struct plock_rec *l = &g_plocks[i];
        if (!l->used || l->owner == owner || strcmp(l->path, path) != 0)
            continue;
        if (!plock_overlap(l, start, end))
            continue;
        if (type != 1 && l->type != 1)
            continue; /* чтение с чтением не конфликтует */
        if (out) {
            out->type = l->type;
            out->start = l->start;
            out->end = l->end;
            out->owner = l->owner;
        }
        return true;
    }
    return false;
}

static int plock_alloc(void)
{
    for (int i = 0; i < PLOCK_MAX; i++)
        if (!g_plocks[i].used)
            return i;
    return -1;
}

static void plock_add(const char *path, uint64_t owner, int type,
                      int64_t start, int64_t end)
{
    int i = plock_alloc();
    if (i < 0)
        return;
    struct plock_rec *l = &g_plocks[i];
    l->used = true;
    strncpy(l->path, path, sizeof(l->path) - 1);
    l->path[sizeof(l->path) - 1] = 0;
    l->owner = owner;
    l->type = type;
    l->start = start;
    l->end = end;
}

/* Наложить блокировку (type 0/1) или снять (type 2) для владельца на [start,end).
   Свои пересекающиеся записи режутся на части. */
int process_lock_apply(const char *path, uint64_t owner, int type,
                       int64_t start, int64_t end)
{
    /* Сначала вырезаем [start,end) из своих записей (сохраняя хвосты). */
    for (int i = 0; i < PLOCK_MAX; i++) {
        struct plock_rec *l = &g_plocks[i];
        if (!l->used || l->owner != owner || strcmp(l->path, path) != 0)
            continue;
        if (!plock_overlap(l, start, end))
            continue;
        int old_type = l->type;
        int64_t ls = l->start, le = l->end;
        l->used = false;
        if (ls < start)
            plock_add(path, owner, old_type, ls, start);
        if (end < le)
            plock_add(path, owner, old_type, end, le);
    }
    if (type == 2)
        return 0;
    if (plock_alloc() < 0)
        return -ENOLCK;
    plock_add(path, owner, type, start, end);
    return 0;
}

void process_lock_release_path(uint64_t owner, const char *path)
{
    (void)process_lock_apply(path, owner, 2, 0, PLOCK_INF);
}

void process_lock_release_owner(uint64_t owner)
{
    for (int i = 0; i < PLOCK_MAX; i++)
        if (g_plocks[i].used && g_plocks[i].owner == owner)
            g_plocks[i].used = false;
}

int process_fd_close(struct process *p, int fd)
{
    struct open_file_desc *ofd = process_fd_get(p, fd);
    if (!ofd)
        return -EBADF;
    p->fds[fd] = NULL;
    p->fd_cloexec[fd] = 0;
    /* POSIX: закрытие любого fd файла снимает все блокировки процесса на нём. */
    if (ofd->kind == OFD_KIND_VFS && ofd->path[0])
        process_lock_release_path(p->pid, ofd->path);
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
    p->fd_cloexec[nfd] = 0; /* dup сбрасывает FD_CLOEXEC у нового fd */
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
    p->fd_cloexec[newfd] = 0;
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
    ofd->flags = (uint32_t)flags | ((flags & 02000000) ? OFD_CLOEXEC : 0);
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

static int copy_region_sameness(struct process *parent, struct process *child,
                                struct vm_region *r)
{
    /* memfd/устройства: те же физ. страницы в ребёнке (общий объект). */
    if (process_add_region_ex(child, r->start, r->end, r->prot, r->flags,
                              r->aux, r->file_off) != 0)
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

static int copy_region_pages(struct process *parent, struct process *child,
                             struct vm_region *r)
{
    uint64_t size = r->end - r->start;
    if ((r->flags & MAP_DEVICE) || (r->flags & REGION_SHARED_PAGES))
        return copy_region_sameness(parent, child, r);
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
    if (r->aux) {
        /* Файловый mmap ребёнка: свой регион-дубль, тот же бэкенд. */
        struct vm_region *cr = region_find(child, r->start);
        if (cr && !cr->aux) {
            cr->aux = r->aux;
            cr->file_off = r->file_off;
            region_aux_ref(cr);
        }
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
    for (int si = 1; si <= 64; si++) {
        if (parent->sig_actions[si].handler == SIG_IGN_HANDLER)
            child->sig_actions[si] = parent->sig_actions[si];
        /* пойманные обработчики в ребёнке сбрасываются в SIG_DFL */
    }
    memcpy(child->comm, parent->comm, sizeof(child->comm));
    child->no_new_privs = parent->no_new_privs;
    child->securebits = parent->securebits;
    child->cap_dropped = parent->cap_dropped;
    child->personality = parent->personality;
    /* pdeath_signal у ребёнка сброшен (семантика fork в Linux) */
    child->mmap_next = parent->mmap_next;
    child->lib_next = parent->lib_next;
    child->entry = parent->entry;
    child->stack_top = parent->stack_top;
    memcpy(child->exepath, parent->exepath, sizeof(child->exepath));
    memcpy(child->rlim_cur, parent->rlim_cur, sizeof(child->rlim_cur));
    memcpy(child->rlim_max, parent->rlim_max, sizeof(child->rlim_max));
    if (parent->fds) {
        for (int i = 0; i < PROCESS_MAX_FDS; i++) {
            struct open_file_desc *ofd = parent->fds[i];
            if (ofd) {
                ofd->refcount++;
                child->fds[i] = ofd;
                child->fd_cloexec[i] = parent->fd_cloexec[i];
            }
        }
    }
    thread_t *pt = sched_get_current();
    uint64_t fsb = pt ? pt->fs_base : 0;
    uint64_t tid = sched_spawn_user(child, frame->rip, frame->rsp, fsb);
    if (tid && pt) {
        /* fork наследует GS, как и FS. */
        thread_t *gt = sched_get_by_tid(tid);
        if (gt)
            gt->gs_base = pt->gs_base;
    }
    if (!tid) {
        destroy_contents(child);
        process_free_shell(child);
        return -ENOMEM;
    }
    thread_t *ct = sched_get_by_tid(tid);
    if (ct) {
        ct->sig_blocked = pt ? pt->sig_blocked : 0;
        ct->affinity = pt ? pt->affinity : 0;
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
    process_lock_release_owner(p->pid);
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
    /* CLONE_CHILD_CLEARTID: занулить tid-слово и разбудить futex-ищущих
       (на этом держатся pthread_join). */
    if (t->clear_tid_addr) {
        uint64_t addr = t->clear_tid_addr;
        t->clear_tid_addr = 0;
        void *kva = process_kva(p, addr);
        if (kva)
            *(volatile int *)kva = 0;
        futex_wake_addr(p, addr, 1);
    }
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

struct wait_trace_scan_ctx {
    struct process *parent;
    int options;
    bool pgid_mode;
    uint64_t want_pgid;
    struct process *found;
    int signo_stopped;
    bool any_traced;
};

static void wait_trace_scan_cb(struct process *x, void *vctx)
{
    struct wait_trace_scan_ctx *ctx = (struct wait_trace_scan_ctx *)vctx;
    if (!x || !ctx->parent || x == ctx->parent || ctx->found)
        return;
    if (x->ptrace_tracer != ctx->parent->pid)
        return;
    if (ctx->pgid_mode && x->pgid != ctx->want_pgid)
        return;
    ctx->any_traced = true;
    if (x->exited) {
        ctx->found = x;
        return;
    }
    if ((ctx->options & 2 /* WUNTRACED */) && x->stopped && !x->stop_reported) {
        ctx->found = x;
        ctx->signo_stopped = x->stop_signal ? x->stop_signal : 20;
    }
}

int process_child_wait_full(struct process *parent, uint64_t pid, int options,
                            int *code_out, uint64_t *pid_out, int *sig_out,
                            int *stop_out, uint64_t *cpu_ns_out)
{
    struct process *c = NULL;
    const bool any_all = (pid == (uint64_t)-1);
    const bool pgid_mode = !any_all && (pid == 0 || (int64_t)pid < 0);
    const uint64_t want_pgid = pgid_mode
        ? (pid == 0 ? (parent ? parent->pgid : 0) : (uint64_t)(-(int64_t)pid))
        : 0;
    const bool any = any_all || pgid_mode;
    int signo_stopped = 0;
    if (sig_out)
        *sig_out = 0;
    if (stop_out)
        *stop_out = 0;
    if (any) {
        for (struct process *ch = parent ? parent->children : NULL; ch;
             ch = ch->child_next) {
            if (pgid_mode && ch->pgid != want_pgid)
                continue;
            if (ch->exited) {
                c = ch;
                break;
            }
            if ((options & 2 /*WUNTRACED*/) && ch->stopped && !ch->stop_reported) {
                c = ch;
                signo_stopped = ch->stop_signal ? ch->stop_signal : 20;
                break;
            }
        }
        if (!c && parent) {
            struct wait_trace_scan_ctx tctx;
            tctx.parent = parent;
            tctx.options = options;
            tctx.pgid_mode = pgid_mode;
            tctx.want_pgid = want_pgid;
            tctx.found = NULL;
            tctx.signo_stopped = 0;
            tctx.any_traced = false;
            process_list_foreach(wait_trace_scan_cb, &tctx);
            if (tctx.found) {
                c = tctx.found;
                signo_stopped = tctx.signo_stopped;
            } else if (tctx.any_traced) {
                return 0;
            }
        }
        if (!c && parent) {
            bool has_child = false;
            for (struct process *ch = parent->children; ch;
                 ch = ch->child_next) {
                if (!pgid_mode || ch->pgid == want_pgid) {
                    has_child = true;
                    break;
                }
            }
            if (has_child)
                return 0;
        }
    } else {
        c = process_find_child(parent, pid);
        if (!c && parent) {
            struct process *t = process_by_pid(pid);
            if (t && t->ptrace_tracer == parent->pid)
                c = t;
        }
        if (!c)
            return -ECHILD;
        if (!c->exited) {
            if ((options & 2) && c->stopped && !c->stop_reported) {
                signo_stopped = c->stop_signal ? c->stop_signal : 20;
            } else {
                return 0;
            }
        }
    }
    if (!c)
        return -ECHILD;
    if (signo_stopped) {
        if (!(options & PROCESS_WAIT_NOWAIT))
            c->stop_reported = true;
        if (cpu_ns_out)
            *cpu_ns_out = c->cpu_ns + c->child_cpu_ns;
        if (stop_out)
            *stop_out = signo_stopped;
        if (pid_out)
            *pid_out = c->pid;
        return 2;
    }
    if (code_out)
        *code_out = c->exit_code;
    if (sig_out)
        *sig_out = c->exit_signal;
    if (pid_out)
        *pid_out = c->pid;
    if (options & PROCESS_WAIT_NOWAIT)
        return 1; /* ребёнок остаётся ждать следующего wait */
    if (cpu_ns_out)
        *cpu_ns_out = c->cpu_ns + c->child_cpu_ns;
    if (parent)
        parent->child_cpu_ns += c->cpu_ns + c->child_cpu_ns;
    destroy_contents(c);
    process_free_shell(c);
    return 1;
}

int process_child_wait_ex(struct process *parent, uint64_t pid, int options,
                          int *code_out, uint64_t *pid_out, int *sig_out,
                          int *stop_out)
{
    return process_child_wait_full(parent, pid, options, code_out, pid_out,
                                   sig_out, stop_out, NULL);
}

int process_child_wait(struct process *parent, uint64_t pid, int *code_out,
                       uint64_t *pid_out)
{
    return process_child_wait_ex(parent, pid, 0, code_out, pid_out, NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* madvise / mremap                                                    */
/* ------------------------------------------------------------------ */

#define MADV_NORMAL_L        0
#define MADV_RANDOM_L        1
#define MADV_SEQUENTIAL_L    2
#define MADV_WILLNEED_L      3
#define MADV_DONTNEED_L      4
#define MADV_FREE_L          8
#define MADV_REMOVE_L        9
#define MADV_DONTFORK_L      10
#define MADV_DOFORK_L        11
#define MADV_MERGEABLE_L     12
#define MADV_UNMERGEABLE_L   13
#define MADV_HUGEPAGE_L      14
#define MADV_NOHUGEPAGE_L    15
#define MADV_DONTDUMP_L      16
#define MADV_WIPEONFORK_L    18
#define MADV_COLD_L          19
#define MADV_PAGEOUT_L       20
#define MADV_POPULATE_READ_L 22
#define MADV_POPULATE_WRITE_L 23

static struct vm_region *region_containing(struct process *p, uint64_t va)
{
    for (struct vm_region *r = p->regions; r; r = r->next)
        if (va >= r->start && va < r->end)
            return r;
    return NULL;
}

int process_madvise(struct process *p, uint64_t addr, uint64_t size, int advice)
{
    uint64_t start, end;
    if (!p || size == 0)
        return -EINVAL;
    start = addr & ~(PAGE_SIZE - 1);
    end = align_up(addr + size);
    switch (advice) {
    case MADV_NORMAL_L:
    case MADV_RANDOM_L:
    case MADV_SEQUENTIAL_L:
    case MADV_WILLNEED_L:
    case MADV_DONTFORK_L:
    case MADV_DOFORK_L:
    case MADV_MERGEABLE_L:
    case MADV_UNMERGEABLE_L:
    case MADV_HUGEPAGE_L:
    case MADV_NOHUGEPAGE_L:
    case MADV_DONTDUMP_L:
    case MADV_COLD_L:
    case MADV_PAGEOUT_L:
    case MADV_POPULATE_READ_L:
    case MADV_POPULATE_WRITE_L:
        return 0;
    case MADV_DONTNEED_L:
    case MADV_FREE_L:
    case MADV_REMOVE_L:
    case MADV_WIPEONFORK_L:
        break;
    default:
        return -EINVAL;
    }
    /* Диапазон обязан целиком лежать в region-ах. */
    for (uint64_t va = start; va < end;) {
        struct vm_region *r = region_containing(p, va);
        if (!r)
            return -ENOMEM;
        va = r->end;
    }
    for (uint64_t va = start; va < end; va += PAGE_SIZE) {
        struct vm_region *r = region_containing(p, va);
        int shared_file = (r->flags & MAP_SHARED) != 0;
        void *kva = process_kva(p, va);
        if (!kva)
            continue;
        if (shared_file) {
            /* MAP_SHARED: DONTNEED сбрасывает только кэш страниц;
               файл/memfd не трогаем. */
            continue;
        }
        if (advice == MADV_REMOVE_L) {
            if (r->aux) {
                /* REMOVE на memfd-приватном регионе: зануление копии. */
                memset(kva, 0, PAGE_SIZE);
            } else {
                return -ENOMEM;
            }
            continue;
        }
        memset(kva, 0, PAGE_SIZE);
    }
    return 0;
}

#define MREMAP_MAYMOVE_L 1
#define MREMAP_FIXED_L   2
#define MREMAP_DONTUNMAP_L 4

uint64_t process_mremap(struct process *p, uint64_t old_addr, uint64_t old_size,
                        uint64_t new_size, uint64_t flags, uint64_t new_addr)
{
    uint64_t osz, nsz, dst;
    struct vm_region *r;
    if (!p || new_size == 0)
        return (uint64_t)-EINVAL;
    if (flags & ~(uint64_t)(MREMAP_MAYMOVE_L | MREMAP_FIXED_L | MREMAP_DONTUNMAP_L))
        return (uint64_t)-EINVAL;
    if ((flags & MREMAP_FIXED_L) && !(flags & MREMAP_MAYMOVE_L))
        return (uint64_t)-EINVAL;
    osz = align_up(old_size);
    nsz = align_up(new_size);
    uint64_t ostart = old_addr & ~(PAGE_SIZE - 1);
    r = region_containing(p, ostart);
    if (!r || ostart + osz > r->end)
        return (uint64_t)-ENOMEM;
    if (nsz <= osz && !(flags & MREMAP_FIXED_L) && new_addr == 0) {
        if (nsz < osz)
            process_unmap(p, ostart + nsz, osz - nsz);
        return ostart;
    }
    if (!(flags & (MREMAP_MAYMOVE_L | MREMAP_FIXED_L)))
        return (uint64_t)-EAGAIN;
    if (flags & MREMAP_DONTUNMAP_L)
        return (uint64_t)-EINVAL; /* не поддерживаем (нет защиты от сбоев) */
    if (flags & MREMAP_FIXED_L) {
        dst = new_addr & ~(PAGE_SIZE - 1);
        if (dst + nsz < dst)
            return (uint64_t)-ENOMEM;
        process_unmap(p, dst, nsz);
    } else {
        if (p->mmap_next < nsz + PAGE_SIZE)
            return (uint64_t)-ENOMEM;
        p->mmap_next -= nsz;
        dst = p->mmap_next;
    }
    uint64_t file_off = r->file_off + (ostart - r->start);
    void *aux = r->aux;
    uint32_t prot = r->prot;
    uint32_t rflags = r->flags & ~(uint64_t)MAP_FIXED;
    uint32_t pte = process_prot_to_pte(prot);
    if (process_add_region_ex(p, dst, dst + nsz, prot, rflags, aux, file_off) != 0)
        return (uint64_t)-ENOMEM;
    int shared_obj = aux != NULL && (rflags & MAP_SHARED) != 0;
    for (uint64_t i = 0; i < nsz; i += PAGE_SIZE) {
        uint64_t dva = dst + i;
        if (i < osz) {
            uint64_t phys = process_translate(p, ostart + i);
            if (shared_obj && phys) {
                vmm_map_page(p->pml4, phys, dva, pte);
                continue;
            }
            uint64_t nphys = process_map_page_at(p, dva, prot);
            if (!nphys)
                continue;
            void *dk = process_kva(p, dva);
            void *sk = phys ? process_kva(p, ostart + i) : NULL;
            if (dk)
                memset(dk, 0, PAGE_SIZE);
            if (dk && sk)
                memcpy(dk, sk, PAGE_SIZE);
        } else {
            if (!process_map_page_at(p, dva, prot))
                continue;
            void *dk = process_kva(p, dva);
            if (dk)
                memset(dk, 0, PAGE_SIZE);
        }
    }
    process_unmap(p, ostart, osz);
    return dst;
}
