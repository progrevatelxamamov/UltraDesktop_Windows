/* UltraDesktop - Linux ABI: SysV SHM (shmget/shmat/shmctl/shmdt).
 *
 * Сегменты лежат поверх memfd_obj: страницы те же, что у memfd/mmap, регион
 * помечается REGION_SYSV_SHM (shmdt ищет по биту). Реестр - фиксированная
 * таблица на 128 сегментов; id = seq*128 + slot, как в Linux (seq инкремент
 * при переиспользовании слота). Нужен клиентам X11 (MIT-SHM) и вообще любым
 * Linux-программам с SysV IPC. msg/sem не реализованы (диспетчер отдаёт
 * -ENOSYS) - современному софту они почти не нужны.
 *
 *   UDW/host ABI: shmid_ds в glibc x86-64 раскладке (112 байт): ipc_perm
 *   48 байт (key@0..mode@20, seq@22), shm_segsz@48, atime@56, dtime@64,
 *   ctime@72, cpid@80, lpid@84, nattch@88 (unsigned long).
 */
#include <syscall/syscall.h>
#include <fs/vfs.h>
#include <mm/malloc.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <memory.h>
#include <string.h>
#include <errno.h>
#include <klog.h>
#include <services/globaltimeservice.h>

#define SHM_NSEG      128
#define SHM_MAX_BYTES (512ull << 20)

#define IPC_PRIVATE_L 0
#define IPC_CREAT_L   01000
#define IPC_EXCL_L    02000

#define SHM_RDONLY_L  010000
#define SHM_RND_L     020000
#define SHM_REMAP_L   040000

#define IPC_RMID_L    0
#define IPC_SET_L     1
#define IPC_STAT_L    2
#define IPC_INFO_L    3
#define SHM_LOCK_L    11
#define SHM_UNLOCK_L  12
#define SHM_STAT_L    13
#define SHM_INFO_L    14

struct sysv_shm {
    bool used;
    bool removed;              /* IPC_RMID сделан, ждём последнего detach */
    int32_t key;
    uint16_t mode;             /* shm_perm: права (0777) */
    uint16_t seq;
    uint32_t uid, gid, cuid, cgid;
    struct memfd_obj *obj;     /* держит 1 ссылку, пока жив сегмент */
    uint64_t segsz;
    int32_t cpid, lpid;
    int nattch;
    uint64_t atime, dtime, ctime;
};

static struct sysv_shm g_shm[SHM_NSEG];

static uint64_t shm_now(void)
{
    return (uint64_t)time_get_realtime_epoch_sec();
}

static int shm_id_encode(const struct sysv_shm *e, int slot)
{
    return (int)e->seq * SHM_NSEG + slot;
}

/* Разобрать user id: возвращает слот или -1. */
static int shm_slot_of(uint64_t id)
{
    uint64_t slot = id % SHM_NSEG;
    uint64_t seq = id / SHM_NSEG;
    struct sysv_shm *e = &g_shm[slot];
    if (!e->used || e->seq != seq)
        return -1;
    return (int)slot;
}

static struct sysv_shm *shm_find_key(int32_t key)
{
    int i;
    for (i = 0; i < SHM_NSEG; i++) {
        struct sysv_shm *e = &g_shm[i];
        if (e->used && !e->removed && e->key == key)
            return e;
    }
    return NULL;
}

static void shm_free_slot(int slot)
{
    struct sysv_shm *e = &g_shm[slot];
    uint16_t seq = (uint16_t)(e->seq + 1);
    if (e->obj) {
        memfd_unref(e->obj);
        e->obj = NULL;
    }
    memset(e, 0, sizeof(*e));
    e->seq = seq;
    e->used = false;
}

int64_t sys_shmget(struct process *p, uint64_t key_u, uint64_t size,
                   uint64_t flg)
{
    int32_t key = (int32_t)key_u;
    struct sysv_shm *e;
    int i, slot = -1;

    if (key != 0) {
        e = shm_find_key(key);
        if (e) {
            if ((flg & IPC_CREAT_L) && (flg & IPC_EXCL_L))
                return -EEXIST;
            if (size > e->segsz)
                return -EINVAL;
            return shm_id_encode(e, (int)(e - g_shm));
        }
        if (!(flg & IPC_CREAT_L))
            return -ENOENT;
    }
    if (size == 0)
        return -EINVAL;
    if (size > SHM_MAX_BYTES)
        return -ENOMEM;
    for (i = 0; i < SHM_NSEG; i++) {
        if (!g_shm[i].used) { slot = i; break; }
    }
    if (slot < 0)
        return -ENOMEM;
    e = &g_shm[slot];
    {
        char nm[24];
        uint64_t need = (size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
        /* Имя в memfd-реестре /dev/shm: sysvshm-<slot>-<seq>. */
        memcpy(nm, "sysvshm-", 8);
        nm[8] = (char)('0' + (slot / 100) % 10);
        nm[9] = (char)('0' + (slot / 10) % 10);
        nm[10] = (char)('0' + slot % 10);
        nm[11] = '-';
        nm[12] = (char)('0' + (e->seq % 10));
        nm[13] = 0;
        e->obj = memfd_create_obj(nm);
        if (!e->obj)
            return -ENOMEM;
        if (memfd_truncate_obj(e->obj, need) != 0) {
            memfd_unref(e->obj);
            e->obj = NULL;
            return -ENOMEM;
        }
        e->segsz = need;
    }
    e->used = true;
    e->removed = false;
    e->key = key;
    e->mode = (uint16_t)(flg & 0777);
    e->uid = p->cred.uid;
    e->gid = p->cred.gid;
    e->cuid = p->cred.uid;
    e->cgid = p->cred.gid;
    e->cpid = p->pid;
    e->lpid = 0;
    e->nattch = 0;
    e->atime = e->dtime = 0;
    e->ctime = shm_now();
    return shm_id_encode(e, slot);
}

int64_t sys_shmat(struct process *p, uint64_t id, uint64_t addr, uint64_t flg)
{
    int slot = shm_slot_of(id);
    struct sysv_shm *e;
    struct memfd_obj *o;
    uint64_t need, va;
    uint32_t prot, pte;
    int64_t r;

    if (slot < 0)
        return -EINVAL;
    e = &g_shm[slot];
    if (e->removed)
        return -EIDRM;
    if (flg & SHM_REMAP_L)
        return -EINVAL;
    o = e->obj;
    if (!o)
        return -EINVAL;
    need = e->segsz;
    if (need == 0)
        need = PAGE_SIZE;
    if (e->segsz > 0) {
        r = memfd_ensure_obj(o, need / PAGE_SIZE - 1);
        if (r != 0)
            return r;
    }
    if (addr && (flg & SHM_RND_L))
        addr &= ~(uint64_t)(PAGE_SIZE - 1);
    r = map_place(p, addr, need, 0, &va);
    if (r != 0)
        return r;
    prot = (flg & SHM_RDONLY_L) ? PROT_READ : (PROT_READ | PROT_WRITE);
    pte = process_prot_to_pte(prot);
    for (uint64_t i = 0; i < need; i += PAGE_SIZE) {
        uint64_t idx = i / PAGE_SIZE;
        uint64_t phys = idx < o->npages ? o->pages[idx] : 0;
        if (!phys || vmm_map_page(p->pml4, phys, va + i, pte) != 0) {
            process_unmap(p, va, i);
            return -ENOMEM;
        }
    }
    if (process_add_region_ex(p, va, va + need, prot,
                              MAP_SHARED | REGION_SHARED_PAGES | REGION_SYSV_SHM,
                              o, 0) != 0) {
        process_unmap(p, va, need);
        return -ENOMEM;
    }
    e->nattch++;
    e->lpid = p->pid;
    e->atime = shm_now();
    return (int64_t)va;
}

/* Вызывается из process.c при освобождении региона процесса (exit/reset):
 * процесс умер, не сделав shmdt, - снимаем его attach с сегмента. */
void shm_on_region_free(struct process *p, struct vm_region *r)
{
    int i;
    (void)p;
    if (!r || !(r->flags & REGION_SYSV_SHM) || !r->aux)
        return;
    for (i = 0; i < SHM_NSEG; i++) {
        struct sysv_shm *e = &g_shm[i];
        if (e->used && e->obj == (struct memfd_obj *)r->aux) {
            if (e->nattch > 0)
                e->nattch--;
            e->dtime = shm_now();
            if (e->removed && e->nattch == 0)
                shm_free_slot(i);
            break;
        }
    }
}

int64_t sys_shmdt(struct process *p, uint64_t addr)
{
    struct vm_region *r;

    for (r = p->regions; r; r = r->next) {
        if (r->start == addr && (r->flags & REGION_SYSV_SHM)) {
            uint64_t len = r->end - r->start;
            void *aux = r->aux;
            int i;
            process_unmap(p, addr, len);
            for (i = 0; i < SHM_NSEG; i++) {
                struct sysv_shm *e = &g_shm[i];
                if (e->used && e->obj == (struct memfd_obj *)aux) {
                    if (e->nattch > 0)
                        e->nattch--;
                    e->dtime = shm_now();
                    if (e->removed && e->nattch == 0)
                        shm_free_slot(i);
                    break;
                }
            }
            return 0;
        }
    }
    return -EINVAL;
}

/* Заполнить glibc shmid_ds (112 байт) в ядровом буфере dst. */
static void shm_fill_ds(const struct sysv_shm *e, uint8_t *dst)
{
    uint32_t u32;
    uint16_t u16;
    uint64_t u64;

    memset(dst, 0, 112);
    memcpy(dst + 0, &e->key, 4);
    u32 = e->uid;  memcpy(dst + 4, &u32, 4);
    u32 = e->gid;  memcpy(dst + 8, &u32, 4);
    u32 = e->cuid; memcpy(dst + 12, &u32, 4);
    u32 = e->cgid; memcpy(dst + 16, &u32, 4);
    u16 = e->mode; memcpy(dst + 20, &u16, 2);
    u16 = e->seq;  memcpy(dst + 22, &u16, 2);
    u64 = e->segsz; memcpy(dst + 48, &u64, 8);
    u64 = e->atime; memcpy(dst + 56, &u64, 8);
    u64 = e->dtime; memcpy(dst + 64, &u64, 8);
    u64 = e->ctime; memcpy(dst + 72, &u64, 8);
    u32 = (uint32_t)e->cpid; memcpy(dst + 80, &u32, 4);
    u32 = (uint32_t)e->lpid; memcpy(dst + 84, &u32, 4);
    u64 = (uint64_t)e->nattch; memcpy(dst + 88, &u64, 8);
}

static int shm_count_used(void)
{
    int i, n = 0;
    for (i = 0; i < SHM_NSEG; i++)
        if (g_shm[i].used && !g_shm[i].removed)
            n++;
    return n;
}

static uint64_t shm_total_bytes(void)
{
    int i;
    uint64_t t = 0;
    for (i = 0; i < SHM_NSEG; i++)
        if (g_shm[i].used && !g_shm[i].removed)
            t += g_shm[i].segsz;
    return t;
}

static int shm_highest_slot(void)
{
    int i, h = -1;
    for (i = 0; i < SHM_NSEG; i++)
        if (g_shm[i].used)
            h = i;
    return h;
}

int64_t sys_shmctl(struct process *p, uint64_t id, uint64_t cmd_u, uint64_t buf)
{
    int cmd = (int)cmd_u;
    int slot;
    struct sysv_shm *e;

    /* Команды без сегмента. */
    if (cmd == IPC_INFO_L) {
        uint8_t tmp[48];
        uint64_t tot;
        int32_t used_ids;
        if (!buf)
            return -EFAULT;
        memset(tmp, 0, sizeof(tmp));
        used_ids = shm_count_used();
        memcpy(tmp + 0, &used_ids, 4);
        tot = shm_total_bytes();
        memcpy(tmp + 8, &tot, 8);
        if (sys_copy_to_user(p, (void *)(uintptr_t)buf, tmp, sizeof(tmp)) != 0)
            return -EFAULT;
        return shm_highest_slot();
    }
    if (cmd == SHM_INFO_L) {
        uint8_t tmp[48];
        uint64_t tot, mx = 0;
        int i;
        if (!buf)
            return -EFAULT;
        for (i = 0; i < SHM_NSEG; i++)
            if (g_shm[i].used && g_shm[i].segsz > mx)
                mx = g_shm[i].segsz;
        memset(tmp, 0, sizeof(tmp));
        tot = shm_total_bytes();
        memcpy(tmp + 8, &tot, 8);        /* shm_tot */
        memcpy(tmp + 16, &mx, 8);        /* shm_dt: макс. сегмент (для SHM_INFO) */
        tot = (uint64_t)shm_count_used() * PAGE_SIZE;
        memcpy(tmp + 24, &tot, 8);       /* shm_ltot приблизительно */
        if (sys_copy_to_user(p, (void *)(uintptr_t)buf, tmp, sizeof(tmp)) != 0)
            return -EFAULT;
        return shm_highest_slot();
    }

    slot = shm_slot_of(id);
    if (slot < 0)
        return -EINVAL;
    e = &g_shm[slot];

    switch (cmd) {
    case IPC_RMID_L:
        if (e->removed)
            return -EIDRM;
        e->removed = true;
        e->dtime = shm_now();
        if (e->nattch == 0)
            shm_free_slot(slot);
        return 0;
    case IPC_STAT_L:
    case SHM_STAT_L: {
        uint8_t tmp[112];
        if (e->removed)
            return -EIDRM;
        if (!buf)
            return -EFAULT;
        shm_fill_ds(e, tmp);
        if (sys_copy_to_user(p, (void *)(uintptr_t)buf, tmp, sizeof(tmp)) != 0)
            return -EFAULT;
        e->atime = shm_now();
        return cmd == SHM_STAT_L ? slot : 0;
    }
    case IPC_SET_L: {
        uint8_t tmp[48];
        if (e->removed)
            return -EIDRM;
        if (!buf)
            return -EFAULT;
        if (sys_copy_from_user(p, tmp, (const void *)(uintptr_t)buf, sizeof(tmp)) != 0)
            return -EFAULT;
        memcpy(&e->uid, tmp + 4, 4);
        memcpy(&e->gid, tmp + 8, 4);
        memcpy(&e->mode, tmp + 20, 2);
        e->mode &= 0777;
        e->ctime = shm_now();
        return 0;
    }
    case SHM_LOCK_L:
    case SHM_UNLOCK_L:
        return e->removed ? -EIDRM : 0;
    default:
        return -EINVAL;
    }
}
