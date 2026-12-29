// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git

#include <drv/drivers/nvme.h>
#include <drv/drvf.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <limine.h>
#include <memory.h>
#include <klog.h>
#include <stb.h>
#include <services/diskservice.h>
#include <scheduler/scheduler.h>

extern struct limine_hhdm_request dump_of_hhdm_request;

/* Флаги страниц x86_64 для некэшируемого MMIO */
#ifndef PTE_PCD
#define PTE_PCD             (1ULL << 4) /* Cache Disable */
#endif
#ifndef PTE_PWT
#define PTE_PWT             (1ULL << 3) /* Write-Through */
#endif

/* Константы спецификации NVMe */
#define QUEUE_SIZE          16
#define NVME_PAGE_SIZE      4096
#define BUF_PAGES           64
#define BUF_BYTES           (NVME_PAGE_SIZE * BUF_PAGES)
#define CMD_TIMEOUT_MS      5000

/* Смещения регистров BAR0 */
#define R_CAP               0x00
#define R_VS                0x08
#define R_INTMS             0x0C
#define R_INTMC             0x10
#define R_CC                0x14
#define R_CSTS              0x1C
#define R_AQA               0x24
#define R_ASQ               0x28
#define R_ACQ               0x30

/* Биты управления (CC) и статуса (CSTS) */
#define CC_EN               (1u << 0)
#define CC_CSS_NVM          (0u << 4)
#define CC_MPS_4K           (0u << 7)
#define CC_SQES             (6u << 16)  /* 2^6 = 64 байта */
#define CC_CQES             (4u << 20)  /* 2^4 = 16 байт  */
#define CC_SHN              (1u << 14)
#define CSTS_RDY            (1u << 0)
#define CSTS_CFS            (1u << 1)
#define CSTS_SHST           (3u << 2)
#define CSTS_SHDONE         (2u << 2)

/* Команды Admin и IO */
#define ADM_CREATE_SQ       0x01
#define ADM_CREATE_CQ       0x05
#define ADM_IDENTIFY        0x06
#define ADM_FEATURES        0x09
#define IO_WRITE            0x01
#define IO_READ             0x02

/* Структура команды NVMe (строго 64 байта) */
typedef struct __attribute__((packed)) {
    uint32_t dw0;
    uint32_t nsid;
    uint64_t rsv;
    uint64_t meta;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t dw10;
    uint32_t dw11;
    uint32_t dw12;
    uint32_t dw13;
    uint32_t dw14;
    uint32_t dw15;
} nvme_cmd_t;

_Static_assert(sizeof(nvme_cmd_t) == 64, "NVMe Command must be 64 bytes");

/* Структура очереди (Submission / Completion) */
typedef struct {
    volatile nvme_cmd_t *sq;
    volatile uint32_t   *cq; /* 16 байт на ответ (4 x uint32_t) */
    uint64_t sq_phys;
    uint64_t cq_phys;
    uint32_t tail;
    uint32_t head;
    uint32_t phase;
    uint32_t id;
} nvme_queue_t;

/* Контроллер NVMe */
typedef struct {
    volatile uint8_t *bar;
    uint32_t stride;
    uint32_t max_bytes;
    nvme_queue_t adm;
    nvme_queue_t io;
    uint64_t buf_phys;
    uint64_t list_phys;
    uint8_t *buf;
    char model[41];
    bool dead;
    volatile int busy;
} nvme_ctrl_t;

/* Логический диск (Namespace) */
typedef struct {
    nvme_ctrl_t *ctrl;
    uint32_t nsid;
    uint32_t shift;    /* 9 = 512 байт, 12 = 4096 байт */
    uint64_t sectors;  /* В 512-байтных секторах */
    char model[48];
    disk_t *disk_svc_entry;
} nvme_disk_t;

static nvme_ctrl_t g_ctrls[NVME_MAX_CTRL];
static int         g_nctrl = 0;
static nvme_disk_t g_disks[NVME_MAX_DISKS];
static int         g_ndisk = 0;

/* ========================================================================= */
/* Вспомогательные функции памяти и MMIO                                      */
/* ========================================================================= */

static inline void *phys_to_virt(uint64_t phys) {
    uint64_t hhdm = pmm_get_hhdmoffset();
    if (!hhdm) return NULL;
    if (phys >= hhdm) return (void *)(uintptr_t)phys;
    return (void *)(uintptr_t)(hhdm + phys);
}

static inline uint64_t virt_to_phys(void *virt) {
    uint64_t hhdm = pmm_get_hhdmoffset();
    uint64_t addr = (uint64_t)(uintptr_t)virt;
    if (!hhdm) return addr;
    if (addr >= hhdm) return addr - hhdm;
    return addr;
}

static void *map_mmio(uint64_t phys, size_t size) {
    return vmm_map_mmio(phys, size,
        PTE_PRESENT | PTE_WRITABLE | PTE_NX | PTE_CACHE_DISABLE | PTE_WRITE_THROUGH);
}

static void spin_ms(uint32_t ms) {
    uint64_t target = sched_get_time_ns() + (uint64_t)ms * 1000000ULL;
    while (sched_get_time_ns() < target) {
        __builtin_ia32_pause();
    }
}

/* Синхронизация контроллера */
static inline void ctrl_lock(nvme_ctrl_t *c) {
    while (__atomic_exchange_n(&c->busy, 1, __ATOMIC_ACQUIRE)) {
        __builtin_ia32_pause();
    }
}

static inline void ctrl_unlock(nvme_ctrl_t *c) {
    __atomic_store_n(&c->busy, 0, __ATOMIC_RELEASE);
}

/* Доступ к регистрам NVMe */
static inline uint32_t rd(nvme_ctrl_t *c, uint32_t off) {
    return *(volatile uint32_t *)(c->bar + off);
}

static inline void wr(nvme_ctrl_t *c, uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(c->bar + off) = v;
}

static inline uint64_t rd64(nvme_ctrl_t *c, uint32_t off) {
    return *(volatile uint64_t *)(c->bar + off);
}

static inline void wr64(nvme_ctrl_t *c, uint32_t off, uint64_t v) {
    *(volatile uint64_t *)(c->bar + off) = v;
}

/* Ожидание готовности контроллера */
static bool wait_ready(nvme_ctrl_t *c, uint32_t want, uint32_t ms) {
    for (uint32_t i = 0;; ++i) {
        uint32_t s = rd(c, R_CSTS);
        if (s == 0xFFFFFFFF) return false; /* Устройство отключено/отвалилось */
        if ((s & CSTS_RDY) == want) return true;
        if (want && (s & CSTS_CFS)) return false; /* Фатальная ошибка контроллера */
        if (i >= ms) return false;
        spin_ms(1);
    }
}

/* ========================================================================= */
/* Отправка команды и опрос завершения (Polling)                             */
/* ========================================================================= */

static int submit(nvme_ctrl_t *c, nvme_queue_t *q, nvme_cmd_t cmd) {
    if (c->dead) return -1;

    /* Присваиваем command_id равным номеру слота */
    cmd.dw0 = (cmd.dw0 & 0xFFFF) | (q->tail << 16);

    volatile uint32_t *dst = (volatile uint32_t *)&q->sq[q->tail];
    const uint32_t    *src = (const uint32_t *)&cmd;
    for (int i = 0; i < 16; ++i) dst[i] = src[i];

    q->tail = (q->tail + 1) % QUEUE_SIZE;
    
    /* Барьер памяти: дескриптор команды должен быть записан в память до Doorbell */
    __asm__ volatile("mfence" ::: "memory");

    /* Звоним в Submission Doorbell */
    wr(c, 0x1000 + (2 * q->id) * c->stride, q->tail);

    volatile uint32_t *entry = q->cq + q->head * 4;
    bool got = false;

    /* Короткий опрос (в большинстве случаев ответ готов мгновенно) */
    for (uint32_t i = 0; i < 200000; ++i) {
        uint32_t dw3 = entry[3];
        if (((dw3 >> 16) & 1) == q->phase) {
            got = true;
            break;
        }
        __builtin_ia32_pause();
    }

    for (uint32_t ms = 0; !got && ms < CMD_TIMEOUT_MS; ++ms) {
        spin_ms(1);
        uint32_t dw3 = entry[3];
        if (((dw3 >> 16) & 1) == q->phase) {
            got = true;
            break;
        }
    }

    if (!got) {
        c->dead = true;
        kprintf(0, "[NVMe] ERROR: Timeout waiting for queue %u!\n\r", q->id);
        return -1;
    }

    __asm__ volatile("lfence" ::: "memory");
    int status = (int)((entry[3] >> 17) & 0x7FF);

    q->head = (q->head + 1) % QUEUE_SIZE;
    if (q->head == 0) q->phase ^= 1;

    /* Звоним в Completion Doorbell */
    wr(c, 0x1000 + (2 * q->id + 1) * c->stride, q->head);

    return status;
}

static bool make_queue(nvme_queue_t *q, uint32_t id) {
    memset(q, 0, sizeof(*q));
    q->id = id;
    q->phase = 1;

    void *sq_mem = pmm_alloc(1);
    void *cq_mem = pmm_alloc(1);
    if (!sq_mem || !cq_mem) {
        if (sq_mem) pmm_free(sq_mem, 1);
        if (cq_mem) pmm_free(cq_mem, 1);
        return false;
    }

    q->sq_phys = virt_to_phys(sq_mem);
    q->cq_phys = virt_to_phys(cq_mem);
    if (!phys_to_virt(q->sq_phys) || !phys_to_virt(q->cq_phys)) {
        pmm_free(sq_mem, 1);
        pmm_free(cq_mem, 1);
        return false;
    }

    memset(phys_to_virt(q->sq_phys), 0, NVME_PAGE_SIZE);
    memset(phys_to_virt(q->cq_phys), 0, NVME_PAGE_SIZE);

    q->sq = (volatile nvme_cmd_t *)phys_to_virt(q->sq_phys);
    q->cq = (volatile uint32_t *)phys_to_virt(q->cq_phys);

    return true;
}

static int nvme_identify(nvme_ctrl_t *c, uint32_t what, uint32_t ns) {
    memset(c->buf, 0, NVME_PAGE_SIZE);
    nvme_cmd_t k;
    memset(&k, 0, sizeof(k));
    k.dw0  = ADM_IDENTIFY;
    k.nsid = ns;
    k.prp1 = c->buf_phys;
    k.dw10 = what;
    return submit(c, &c->adm, k);
}

static inline uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t le64(const uint8_t *p) {
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

/* ========================================================================= */
/* Интеграция с diskservice                                                  */
/* ========================================================================= */

static int nvme_ops_read(disk_t *d, uint64_t lba, uint32_t count, void *buf);
static int nvme_ops_write(disk_t *d, uint64_t lba, uint32_t count, const void *buf);

static const disk_ops_t g_nvme_disk_ops = {
    .read_blocks  = nvme_ops_read,
    .write_blocks = nvme_ops_write,
    .flush        = NULL,
};

static void add_disk(nvme_ctrl_t *c, uint32_t ns, bool several) {
    if (g_ndisk >= NVME_MAX_DISKS || nvme_identify(c, 0, ns) != 0) return;

    uint64_t size = le64(c->buf);
    uint32_t fmt = le32(c->buf + 128 + (c->buf[26] & 15) * 4);
    uint32_t shift = (fmt >> 16) & 255;

    if (!size || shift < 9 || shift > 12) return;
    if (fmt & 0xFFFF) {
        kprintf(0, "[NVMe] Unsupported metadata bytes on %s\n\r", c->model);
        return;
    }

    nvme_disk_t *d = &g_disks[g_ndisk++];
    memset(d, 0, sizeof(*d));
    d->ctrl = c;
    d->nsid = ns;
    d->shift = shift;
    d->sectors = size << (shift - 9); /* Нормализуем в 512-байтные секторы */

    int k = 0;
    for (; c->model[k]; ++k) d->model[k] = c->model[k];
    if (several && ns < 100) {
        d->model[k++] = ' ';
        d->model[k++] = '#';
        if (ns > 9) d->model[k++] = (char)('0' + ns / 10);
        d->model[k++] = (char)('0' + ns % 10);
    }
    d->model[k] = '\0';

    d->disk_svc_entry = disk_register(DISK_TYPE_NVME, NULL, d->model, d->sectors, 512, &g_nvme_disk_ops, d);
}

/* ========================================================================= */
/* Запуск и конфигурация контроллера                                         */
/* ========================================================================= */

static void nvme_start_ctrl(device_t *dev) {
    if (g_nctrl >= NVME_MAX_CTRL) return;
    nvme_ctrl_t *c = &g_ctrls[g_nctrl];
    memset(c, 0, sizeof(*c));
    c->model[0] = '\0';

    uint32_t pci_cmd_stat = pci_cfg_read32(dev->bus_num, dev->slot, dev->func, 0x04);
    uint32_t new_cmd = (pci_cmd_stat & 0xFFFF) | (1u << 2) | (1u << 1);
    pci_cfg_write32(dev->bus_num, dev->slot, dev->func, 0x04, new_cmd);

    if (dev->bars[0] & 0x1u) return;
    uint64_t phys = pci_bar_address(dev, 0);
    if (!phys) return;

    c->bar = (volatile uint8_t *)map_mmio(phys, 0x4000);
    if (!c->bar) return;

    uint64_t cap = rd64(c, R_CAP);
    if (cap == ~0ull) return;

    /* Doorbell Stride */
    c->stride = 4u << ((cap >> 32) & 15);
    size_t needed_mmio = 0x1000 + 8 * c->stride;
    if (needed_mmio > 0x4000) {
        c->bar = (volatile uint8_t *)map_mmio(phys, needed_mmio);
        if (!c->bar) return;
    }

    /* Таймаут контроллера из CAP.TO (в единицах по 500 мс) */
    uint32_t to_val = (uint32_t)((cap >> 24) & 255);
    uint32_t wait_ms = to_val * 500 + 1000;
    if (wait_ms < 5000) wait_ms = 5000;

    if ((cap >> 48) & 15) {
        kprintf(0, "[NVMe] Error: Controller does not support 4KB pages\n\r");
        return;
    }

    /* 1. Останавливаем контроллер (CC.EN = 0), если он был включен BIOS */
    if (rd(c, R_CSTS) & CSTS_RDY) {
        wr(c, R_CC, rd(c, R_CC) & ~CC_EN);
    }
    if (!wait_ready(c, 0, wait_ms)) {
        kprintf(0, "[NVMe] Error: Controller failed to stop (CSTS=0x%x)\n\r", rd(c, R_CSTS));
        return;
    }

    /* 2. Выделение DMA-буферов и очередей */
    void *buf_mem  = pmm_alloc(BUF_PAGES);
    void *list_mem = pmm_alloc(1);
    if (!buf_mem || !list_mem || !make_queue(&c->adm, 0) || !make_queue(&c->io, 1)) {
        kprintf(0, "[NVMe] Error: Memory allocation failed\n\r");
        return;
    }

    c->buf_phys  = virt_to_phys(buf_mem);
    c->list_phys = virt_to_phys(list_mem);
    c->buf       = (uint8_t *)phys_to_virt(c->buf_phys);
    if (!c->buf || !phys_to_virt(c->list_phys)) {
        kprintf(0, "[NVMe] Error: Memory allocation failed\n\r");
        return;
    }
    c->max_bytes = BUF_BYTES;

    uint64_t *list = (uint64_t *)phys_to_virt(c->list_phys);
    memset(list, 0, NVME_PAGE_SIZE);
    for (uint32_t i = 1; i < BUF_PAGES; ++i) {
        list[i - 1] = c->buf_phys + i * NVME_PAGE_SIZE;
    }

    /* 3. Настройка очередей Admin */
    wr(c, R_AQA, ((QUEUE_SIZE - 1) << 16) | (QUEUE_SIZE - 1));
    wr64(c, R_ASQ, c->adm.sq_phys);
    wr64(c, R_ACQ, c->adm.cq_phys);

    /* 4. Запуск контроллера (CC.EN = 1) */
    wr(c, R_CC, CC_SQES | CC_CQES | CC_CSS_NVM | CC_MPS_4K | CC_EN);
    if (!wait_ready(c, CSTS_RDY, wait_ms)) {
        kprintf(0, "[NVMe] Error: Controller failed to become ready! CSTS=0x%x\n\r", rd(c, R_CSTS));
        return;
    }

    /* 5. Маскируем аппаратные прерывания (работаем опросом) */
    wr(c, R_INTMS, 0xFFFFFFFF);

    /* 6. Идентификация контроллера и чтение модели */
    if (nvme_identify(c, 1, 0) != 0) {
        kprintf(0, "[NVMe] Error: Identify Controller failed!\n\r");
        return;
    }

    memcpy(c->model, c->buf + 24, 40);
    c->model[40] = '\0';

    int k = 40;
    while (k > 0 && (c->model[k - 1] == ' ' || c->model[k - 1] == '\0')) {
        --k;
    }
    c->model[k] = '\0';

    kprintf(0, "[NVMe] Found drive: %s\n\r", c->model);

    uint8_t mdts = c->buf[77];
    if (mdts && mdts < 16 && (NVME_PAGE_SIZE << mdts) < c->max_bytes) {
        c->max_bytes = NVME_PAGE_SIZE << mdts;
    }

    /* 7. Создаем пару I/O очередей */
    nvme_cmd_t f;
    memset(&f, 0, sizeof(f));
    f.dw0 = ADM_FEATURES;
    f.dw10 = 7; /* Number of Queues */
    f.dw11 = ((1 - 1) << 16) | (1 - 1); /* 1 SQ, 1 CQ */
    submit(c, &c->adm, f);

    nvme_cmd_t cq;
    memset(&cq, 0, sizeof(cq));
    cq.dw0 = ADM_CREATE_CQ;
    cq.prp1 = c->io.cq_phys;
    cq.dw10 = ((QUEUE_SIZE - 1) << 16) | 1; /* Size & CQID = 1 */
    cq.dw11 = 1; /* Physically Contiguous, Interrupts Disabled */

    nvme_cmd_t sq;
    memset(&sq, 0, sizeof(sq));
    sq.dw0 = ADM_CREATE_SQ;
    sq.prp1 = c->io.sq_phys;
    sq.dw10 = ((QUEUE_SIZE - 1) << 16) | 1; /* Size & SQID = 1 */
    sq.dw11 = (1u << 16) | 1; /* CQID = 1 */

    if (submit(c, &c->adm, cq) != 0 || submit(c, &c->adm, sq) != 0) {
        kprintf(0, "[NVMe] Failed to create I/O queues for %s\n\r", c->model);
        return;
    }

    ++g_nctrl;

    /* 8. Поиск активных Namespaces */
    uint32_t ids[NVME_MAX_DISKS];
    int n = 0;
    if (nvme_identify(c, 2, 0) == 0) {
        for (int i = 0; i < NVME_MAX_DISKS; ++i) {
            uint32_t v = le32(c->buf + i * 4);
            if (!v) break;
            ids[n++] = v;
        }
    }
    if (!n) ids[n++] = 1;

    for (int i = 0; i < n; ++i) {
        add_disk(c, ids[i], n > 1);
    }
}

/* ========================================================================= */
/* Чтение и запись                                                           */
/* ========================================================================= */

static bool xfer(nvme_disk_t *d, uint64_t lba, uint32_t blocks, bool write) {
    nvme_ctrl_t *c = d->ctrl;
    uint32_t bytes = blocks << d->shift;

    nvme_cmd_t k;
    memset(&k, 0, sizeof(k));
    k.dw0  = write ? IO_WRITE : IO_READ;
    k.nsid = d->nsid;
    k.prp1 = c->buf_phys;
    k.prp2 = (bytes <= NVME_PAGE_SIZE) ? 0 : 
             (bytes <= 2 * NVME_PAGE_SIZE) ? (c->buf_phys + NVME_PAGE_SIZE) : c->list_phys;
    k.dw10 = (uint32_t)lba;
    k.dw11 = (uint32_t)(lba >> 32);
    k.dw12 = blocks - 1;

    int st = submit(c, &c->io, k);
    return (st == 0);
}

static bool rw(int disk_idx, uint64_t lba, uint8_t *p, uint32_t count, bool write) {
    if (disk_idx < 0 || disk_idx >= g_ndisk) return false;
    nvme_disk_t *d = &g_disks[disk_idx];
    if (lba > d->sectors || count > d->sectors - lba) return false;

    ctrl_lock(d->ctrl);

    const uint32_t per = 1u << (d->shift - 9);

    while (count) {
        uint32_t head = (uint32_t)(lba % per);
        uint32_t n = d->ctrl->max_bytes / 512 - head;
        if (n > count) n = count;

        uint32_t blocks = (head + n + per - 1) / per;
        bool part = head || ((head + n) % per);
        uint8_t *at = d->ctrl->buf + head * 512;

        if (!write || part) {
            if (!xfer(d, lba / per, blocks, false)) {
                ctrl_unlock(d->ctrl);
                return false;
            }
        }

        if (write) {
            memcpy(at, p, (uint64_t)n * 512);
            if (!xfer(d, lba / per, blocks, true)) {
                ctrl_unlock(d->ctrl);
                return false;
            }
        } else {
            memcpy(p, at, (uint64_t)n * 512);
        }

        lba += n;
        p += (uint64_t)n * 512;
        count -= n;
    }

    ctrl_unlock(d->ctrl);
    return true;
}

/* ========================================================================= */
/* Мост с diskservice                                                        */
/* ========================================================================= */

static int nvme_ops_read(disk_t *d, uint64_t lba, uint32_t count, void *buf) {
    nvme_disk_t *nd = (nvme_disk_t *)d->priv;
    int idx = (int)(nd - g_disks);
    return rw(idx, lba, (uint8_t *)buf, count, false) ? 0 : -1;
}

static int nvme_ops_write(disk_t *d, uint64_t lba, uint32_t count, const void *buf) {
    nvme_disk_t *nd = (nvme_disk_t *)d->priv;
    int idx = (int)(nd - g_disks);
    return rw(idx, lba, (uint8_t *)buf, count, true) ? 0 : -1;
}

/* ========================================================================= */
/* Привязка к drvm                                                           */
/* ========================================================================= */

static int nvme_driver_probe(device_t *dev) {
    if (dev->type == DEV_TYPE_NVME || 
       (dev->class_code == 0x01 && dev->subclass == 0x08 && dev->prog_if == 0x02)) {
        return 0;
    }
    return -1;
}

static int nvme_driver_start(device_t *dev) {
    int before = g_ndisk;
    nvme_start_ctrl(dev);
    return (g_ndisk > before) ? 0 : -1;
}

static void nvme_driver_remove(device_t *dev) {
    uint64_t phys = pci_bar_address(dev, 0);
    for (int i = 0; i < g_nctrl; i++) {
        nvme_ctrl_t *c = &g_ctrls[i];
        if (!c->bar)
            continue;
        if (phys && virt_to_phys((void *)c->bar) != phys)
            continue;
        c->dead = true;
        for (int spin = 0; spin < 1000000 && c->busy; spin++)
            __builtin_ia32_pause();
        for (int j = 0; j < g_ndisk; j++) {
            nvme_disk_t *d = &g_disks[j];
            if (d->ctrl == c && d->disk_svc_entry) {
                kprintf(0, "[NVMe] removing namespace %u\n\r", d->nsid);
                disk_unregister(d->disk_svc_entry);
                d->disk_svc_entry = NULL;
            }
        }
    }
}

static const struct driver_ops g_nvme_ops = {
    .probe  = nvme_driver_probe,
    .start  = nvme_driver_start,
    .stop   = NULL,
    .remove = nvme_driver_remove,
};

driver_t g_nvme_driver = {
    .name       = "NVMe Controller",
    .class_code = 0x01,
    .subclass   = 0x08,
    .prog_if    = 0x02,
    .bus        = BUS_PCI,
    .type       = DEV_TYPE_NVME,
    .ops        = &g_nvme_ops,
    .priv       = NULL,
};

/* ========================================================================= */
/* Внешний API                                                               */
/* ========================================================================= */

int nvme_get_disk_count(void) { return g_ndisk; }
uint64_t nvme_disk_sectors(int i) { return (i >= 0 && i < g_ndisk) ? g_disks[i].sectors : 0; }
const char *nvme_disk_model(int i) { return (i >= 0 && i < g_ndisk) ? g_disks[i].model : ""; }
bool nvme_disk_read(int i, uint64_t lba, void *buf, uint32_t count) { return rw(i, lba, (uint8_t *)buf, count, false); }
bool nvme_disk_write(int i, uint64_t lba, const void *buf, uint32_t count) { return rw(i, lba, (uint8_t *)buf, count, true); }

void nvme_shutdown(void) {
    for (int i = 0; i < g_nctrl; ++i) {
        nvme_ctrl_t *c = &g_ctrls[i];
        if (c->dead) continue;
        ctrl_lock(c);
        wr(c, R_CC, (rd(c, R_CC) & ~(3u << 14)) | CC_SHN);
        for (int ms = 0; ms < 3000 && (rd(c, R_CSTS) & CSTS_SHST) != CSTS_SHDONE; ++ms) {
            spin_ms(1);
        }
        c->dead = true;
    }
}