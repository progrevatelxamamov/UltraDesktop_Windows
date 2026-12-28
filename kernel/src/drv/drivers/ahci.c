// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git

#include <drv/drivers/ahci.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <limine.h>
#include <memory.h>
#include <klog.h>
#include <stb.h>
#include <services/diskservice.h>

extern struct limine_hhdm_request dump_of_hhdm_request;

/* Битовые маски PxCMD и PxTFD */
#define PXCMD_ST   0x0001
#define PXCMD_FRE  0x0010
#define PXCMD_FR   0x4000
#define PXCMD_CR   0x8000
#define TFD_BSY    0x80
#define TFD_DRQ    0x08
#define MAX_SECT   128

static ahci_disk_t g_disks[AHCI_MAX_DISKS];
static int         g_ndisks = 0;

/* Хелпер: физический адрес -> виртуальный (HHDM) для оперативной памяти */
static inline void *phys_to_virt(uint64_t phys) {
    if (!dump_of_hhdm_request.response) return (void *)phys;
    uint64_t hhdm = dump_of_hhdm_request.response->offset;
    if (phys >= hhdm) return (void *)phys;
    return (void *)(hhdm + phys);
}

/* Хелпер: виртуальный адрес -> физический */
static inline uint64_t virt_to_phys(void *virt) {
    if (!dump_of_hhdm_request.response) return (uint64_t)(uintptr_t)virt;
    uint64_t addr = (uint64_t)(uintptr_t)virt;
    uint64_t hhdm = dump_of_hhdm_request.response->offset;
    if (addr >= hhdm) return addr - hhdm;
    return addr;
}

/* Маппинг MMIO регистров PCI в виртуальное адресное пространство ядра */
static void *map_mmio(uint64_t phys, size_t size) {
    if (!dump_of_hhdm_request.response) return NULL;
    uint64_t hhdm = dump_of_hhdm_request.response->offset;
    uint64_t start_phys = phys & ~(PAGE_SIZE - 1);
    uint64_t end_phys   = (phys + size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    for (uint64_t p = start_phys; p < end_phys; p += PAGE_SIZE) {
        uint64_t virt = hhdm + p;
        vmm_map_page(get_kernel_pml4(), p, virt,
                     PTE_PRESENT | PTE_WRITABLE | PTE_NX);
    }

    return (void *)(hhdm + phys);
}

/* Доступ к регистрам HBA */
static inline volatile uint32_t *hba_reg(volatile uint8_t *abar, uint64_t off) {
    return (volatile uint32_t *)(abar + off);
}

/* Доступ к регистрам конкретного порта SATA */
static inline volatile uint32_t *port_reg(const ahci_disk_t *d, uint64_t off) {
    return (volatile uint32_t *)(d->abar + 0x100 + (uint64_t)d->port_num * 0x80 + off);
}

static void port_stop(ahci_disk_t *d) {
    *port_reg(d, 0x18) &= ~(PXCMD_ST | PXCMD_FRE);
    for (int i = 0; i < 1000000; ++i) {
        if (!(*port_reg(d, 0x18) & (PXCMD_FR | PXCMD_CR))) break;
        __builtin_ia32_pause();
    }
}

static void port_start(ahci_disk_t *d) {
    for (int i = 0; i < 1000000; ++i) {
        if (!(*port_reg(d, 0x18) & PXCMD_CR)) break;
        __builtin_ia32_pause();
    }
    *port_reg(d, 0x18) |= PXCMD_FRE;
    *port_reg(d, 0x18) |= PXCMD_ST;
}

static bool ahci_rebase(ahci_disk_t *d) {
    port_stop(d);

    /* Выделение страниц физической памяти под структуры команд */
    void *clb_mem = pmm_alloc(1);
    void *fb_mem  = pmm_alloc(1);
    void *ct_mem  = pmm_alloc(1);
    
    /* 128 секторов * 512 байт = 64 КБ = 16 страниц */
    size_t buf_pages = (MAX_SECT * 512) / PAGE_SIZE;
    void *buf_mem = pmm_alloc(buf_pages);

    if (!clb_mem || !fb_mem || !ct_mem || !buf_mem)
        return false;

    d->clb_phys = virt_to_phys(clb_mem);
    d->fb_phys  = virt_to_phys(fb_mem);
    d->ct_phys  = virt_to_phys(ct_mem);
    d->buf_phys = virt_to_phys(buf_mem);

    memset(phys_to_virt(d->clb_phys), 0, PAGE_SIZE);
    memset(phys_to_virt(d->fb_phys), 0, PAGE_SIZE);
    memset(phys_to_virt(d->ct_phys), 0, PAGE_SIZE);

    d->buf = (uint8_t *)phys_to_virt(d->buf_phys);

    /* Установка адресов Command List и FIS Base */
    *port_reg(d, 0x00) = (uint32_t)(d->clb_phys & 0xFFFFFFFF);
    *port_reg(d, 0x04) = (uint32_t)(d->clb_phys >> 32);
    *port_reg(d, 0x08) = (uint32_t)(d->fb_phys & 0xFFFFFFFF);
    *port_reg(d, 0x0C) = (uint32_t)(d->fb_phys >> 32);

    uint32_t *clb = (uint32_t *)phys_to_virt(d->clb_phys);
    clb[2] = (uint32_t)(d->ct_phys & 0xFFFFFFFF);
    clb[3] = (uint32_t)(d->ct_phys >> 32);

    /* Сброс прерываний и ошибок */
    *port_reg(d, 0x10) = 0xFFFFFFFF;
    *port_reg(d, 0x30) = 0xFFFFFFFF;

    port_start(d);
    return true;
}

static bool ahci_issue_command(ahci_disk_t *d, uint8_t cmd, uint64_t lba, uint32_t count, bool write) {
    *port_reg(d, 0x10) = 0xFFFFFFFF; // Clear PxIS

    uint32_t bytes = (cmd == 0xEC) ? 512 : (count * 512);
    uint32_t *clb  = (uint32_t *)phys_to_virt(d->clb_phys);

    uint32_t dw0 = 5; /* Command FIS length (5 DWORDS) */
    if (write) dw0 |= (1 << 6);
    dw0 |= (1u << 16); /* 1 PRDT entry */

    clb[0] = dw0;
    clb[1] = 0;

    uint8_t *ct = (uint8_t *)phys_to_virt(d->ct_phys);
    memset(ct, 0, 256);

    uint32_t *prdt = (uint32_t *)(ct + 0x80);
    prdt[0] = (uint32_t)(d->buf_phys & 0xFFFFFFFF);
    prdt[1] = (uint32_t)(d->buf_phys >> 32);
    prdt[2] = 0;
    prdt[3] = (bytes - 1) | (1u << 31); /* Interrupt On Completion */

    /* Setup Command FIS (Register Host to Device) */
    ct[0] = 0x27;
    ct[1] = 0x80; /* Command bit */
    ct[2] = cmd;
    ct[3] = 0;
    ct[4] = lba & 0xFF; 
    ct[5] = (lba >> 8) & 0xFF; 
    ct[6] = (lba >> 16) & 0xFF;
    ct[7] = (cmd == 0xEC) ? 0 : 0x40; /* LBA mode bit */
    ct[8] = (lba >> 24) & 0xFF; 
    ct[9] = (lba >> 32) & 0xFF; 
    ct[10] = (lba >> 40) & 0xFF;
    ct[11] = 0;
    ct[12] = count & 0xFF; 
    ct[13] = (count >> 8) & 0xFF;

    for (int i = 0; i < 1000000; ++i) {
        if (!(*port_reg(d, 0x20) & (TFD_BSY | TFD_DRQ))) break;
        __builtin_ia32_pause();
    }

    *port_reg(d, 0x38) = 1; /* PxCI slot 0 */

    for (int i = 0; i < 20000000; ++i) {
        if (!(*port_reg(d, 0x38) & 1)) break;
        if (*port_reg(d, 0x10) & (1u << 30)) return false; /* Task File Error */
        __builtin_ia32_pause();
    }

    if (*port_reg(d, 0x38) & 1) return false;
    if (*port_reg(d, 0x10) & (1u << 30)) return false;

    return true;
}

static void ahci_identify(ahci_disk_t *d) {
    if (!ahci_issue_command(d, 0xEC, 0, 1, false)) return;

    const uint16_t *w = (const uint16_t *)d->buf;
    uint64_t lba48 = (uint64_t)w[100] | ((uint64_t)w[101] << 16) | 
                     ((uint64_t)w[102] << 32) | ((uint64_t)w[103] << 48);
    uint64_t lba28 = (uint64_t)w[60]  | ((uint64_t)w[61] << 16);

    d->sectors = ((w[83] & (1u << 10)) && lba48) ? lba48 : lba28;

    /* Считывание названия модели со сменой порядка байт */
    int k = 0;
    for (int i = 27; i <= 46; ++i) {
        d->model[k++] = (char)(w[i] >> 8);
        d->model[k++] = (char)(w[i] & 0xFF);
    }
    d->model[k] = '\0';

    /* Обрезка пробелов в конце и начале */
    while (k && d->model[k - 1] == ' ') d->model[--k] = '\0';
    int s = 0;
    while (d->model[s] == ' ') ++s;
    if (s > 0) memmove(d->model, d->model + s, k - s + 1);
}

static bool ahci_rw(int disk, uint64_t lba, void *buf, uint32_t count, bool write) {
    if (disk < 0 || disk >= g_ndisks) return false;
    ahci_disk_t *d = &g_disks[disk];
    uint8_t *p = (uint8_t *)buf;

    while (count) {
        uint32_t n = (count > MAX_SECT) ? MAX_SECT : count;
        if (write) memcpy(d->buf, p, n * 512);

        /* 0x35 = WRITE DMA EXT, 0x25 = READ DMA EXT */
        if (!ahci_issue_command(d, write ? 0x35 : 0x25, lba, n, write))
            return false;

        if (!write) memcpy(p, d->buf, n * 512);
        lba += n;
        p += n * 512;
        count -= n;
    }
    return true;
}

static int ahci_ops_read(disk_t *d, uint64_t lba, uint32_t count, void *buf) {
    ahci_disk_t *ad = (ahci_disk_t *)d->priv;
    return ahci_disk_read(ad->port_num, lba, buf, count) ? 0 : -1;
}

static int ahci_ops_write(disk_t *d, uint64_t lba, uint32_t count, const void *buf) {
    ahci_disk_t *ad = (ahci_disk_t *)d->priv;
    return ahci_disk_write(ad->port_num, lba, buf, count) ? 0 : -1;
}

static const disk_ops_t g_ahci_disk_ops = {
    .read_blocks  = ahci_ops_read,
    .write_blocks = ahci_ops_write,
    .flush        = NULL,
};

/* ========================================================================= */
/* Инициализация контроллера                                                 */
/* ========================================================================= */

static int ahci_driver_probe(device_t *dev) {
    if (dev->type == DEV_TYPE_AHCI || (dev->class_code == 0x01 && dev->subclass == 0x06))
        return 0;
    return -1;
}

static int ahci_driver_start(device_t *dev) {
    /* 1. Включаем Bus Master и Memory Space в PCI Command Register */
    uint16_t cmd = pci_cfg_read16(dev->bus_num, dev->slot, dev->func, 0x04);
    pci_cfg_write32(dev->bus_num, dev->slot, dev->func, 0x04, cmd | (1 << 2) | (1 << 1));

    /* 2. Очищаем физический адрес ABAR от флагов BAR (биты 0..3) */
    uint64_t abar_phys = dev->bars[5] & ~0xFULL;
    if (!abar_phys) return -1;

    /* 3. СМАПИТЬ MMIO СТРАНИЦЫ В PML4 ТАБЛИЦУ ЯДРА */
    volatile uint8_t *abar = (volatile uint8_t *)map_mmio(abar_phys, 0x2000);
    if (!abar) return -1;

    /* 4. BIOS / OS Handoff (BOHC) */
    if (*hba_reg(abar, 0x24) & 1) {
        *hba_reg(abar, 0x28) |= (1u << 1); // OS Ownership
        for (int i = 0; i < 2000000 && (*hba_reg(abar, 0x28) & 1); ++i)
            __builtin_ia32_pause();
    }

    /* 5. Включаем AHCI (GHC.AE = 1) */
    *hba_reg(abar, 0x04) |= (1u << 31);

    bool sss = (*hba_reg(abar, 0x00) & (1u << 27)) != 0;
    uint32_t pi = *hba_reg(abar, 0x0C); // Ports Implemented

    for (int p = 0; p < 32 && g_ndisks < AHCI_MAX_DISKS; ++p) {
        if (!(pi & (1u << p))) continue;

        ahci_disk_t probe;
        probe.abar = abar;
        probe.port_num = p;

        /* Staggered spin-up */
        if (sss && !(*port_reg(&probe, 0x18) & 0x2)) {
            *port_reg(&probe, 0x18) |= 0x2 | 0x4;
            for (int i = 0; i < 20000000 && (*port_reg(&probe, 0x28) & 0xF) != 3; ++i)
                __builtin_ia32_pause();
        }

        uint32_t ssts = *port_reg(&probe, 0x28);
        if ((ssts & 0xF) != 3) continue; /* Устройства нет на порту */

        uint32_t ipm = (ssts >> 8) & 0xF;
        if (ipm != 1) {
            *port_reg(&probe, 0x18) = (*port_reg(&probe, 0x18) & 0x0FFFFFFFu) | (1u << 28);
            for (int i = 0; i < 2000000 && ((*port_reg(&probe, 0x28) >> 8) & 0xF) != 1; ++i)
                __builtin_ia32_pause();
        }

        /* Проверяем сигнатуру SATA (0x00000101) */
        if (*port_reg(&probe, 0x24) != 0x00000101) continue;

        ahci_disk_t *d = &g_disks[g_ndisks];
        d->abar = abar;
        d->port_num = p;

        if (!ahci_rebase(d)) continue;

        ahci_identify(d);
        if (!d->sectors) continue;

        d->present = true;
        uint64_t size_gb = (d->sectors * 512) / (1024 * 1024 * 1024);
        kprintf(0, "[AHCI] Disk %d on Port %d: %s (%llu GB, %llu sectors)\n\r",
                g_ndisks, p, d->model, size_gb, d->sectors);

        disk_register(DISK_TYPE_SATA, NULL, d->model, d->sectors, 512, &g_ahci_disk_ops, d);
        ++g_ndisks;
    }

    return (g_ndisks > 0) ? 0 : -1;
}

/* ========================================================================= */
/* Экспорт в драйверную систему drvm                                         */
/* ========================================================================= */

static const struct driver_ops g_ahci_ops = {
    .probe  = ahci_driver_probe,
    .start  = ahci_driver_start,
    .stop   = NULL,
    .remove = NULL,
};

driver_t g_ahci_driver = {
    .name       = "AHCI SATA Controller",
    .class_code = 0x01,
    .subclass   = 0x06,
    .prog_if    = 0x01,
    .bus        = BUS_PCI,
    .type       = DEV_TYPE_AHCI,
    .ops        = &g_ahci_ops,
    .priv       = NULL,
};

/* ========================================================================= */
/* Внешний API                                                               */
/* ========================================================================= */

int ahci_get_disk_count(void) { return g_ndisks; }
uint64_t ahci_disk_sectors(int i) { return (i >= 0 && i < g_ndisks) ? g_disks[i].sectors : 0; }
const char *ahci_disk_model(int i) { return (i >= 0 && i < g_ndisks) ? g_disks[i].model : ""; }
bool ahci_disk_read(int i, uint64_t lba, void *buf, uint32_t count) { return ahci_rw(i, lba, buf, count, false); }
bool ahci_disk_write(int i, uint64_t lba, const void *buf, uint32_t count) { return ahci_rw(i, lba, (void *)buf, count, true); }
bool ahci_read_sector(uint32_t lba, void *buf) { return ahci_rw(0, lba, buf, 1, false); }
bool ahci_write_sector(uint32_t lba, const void *buf) { return ahci_rw(0, lba, (void *)buf, 1, true); }