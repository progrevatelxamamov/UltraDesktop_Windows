#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <limine.h>
#include <stb.h>
#include <drv/drvf.h>
#include <klog.h>
#include <memory.h>
#include <stb.h>
#include <io.h>

#define PCI_CFG_ADDR 0xCF8u
#define PCI_CFG_DATA 0xCFCu

extern struct limine_rsdp_request dump_of_acpi_request;

device_t drvs[DRV_DEVICES_MAX_COUNT];
bool drvs_des[DRV_DEVICES_MAX_COUNT];

extern STBSP__ASAN uint32_t stbsp__strlen_limited(char const *s, uint32_t limit);

device_t *get_free_slot(void) {
    for (uint64_t i = 0; i < DRV_DEVICES_MAX_COUNT; i++) {
        if (drvs_des[i] == false) {
            drvs_des[i] = true;
            return &drvs[i];
        }
    }

    return NULL;
}

static inline void dev_set_name(device_t *d, const char *s)
{
    if (!s) s = "";
    size_t n = stbsp__strlen_limited(s, DRV_NAME_MAX - 1);
    if (n >= DRV_NAME_MAX) n = DRV_NAME_MAX - 1;
    memcpy(d->name, s, n);
    d->name[n] = '\0';
}

uint32_t pci_cfg_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    uint32_t addr = (1u << 31)
                  | ((uint32_t)bus  << 16)
                  | ((uint32_t)slot << 11)
                  | ((uint32_t)func << 8)
                  | (off & 0xFCu);

    outl(PCI_CFG_ADDR, addr);
    return inl(PCI_CFG_DATA);
}

uint16_t pci_cfg_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    uint32_t v = pci_cfg_read32(bus, slot, func, off & ~0x3u);
    return (uint16_t)(v >> ((off & 0x2u) * 8));
}

uint8_t pci_cfg_read8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    uint32_t v = pci_cfg_read32(bus, slot, func, off & ~0x3u);
    return (uint8_t)(v >> ((off & 0x3u) * 8));
}

void pci_cfg_write32(uint8_t bus, uint8_t slot, uint8_t func,
                            uint8_t off, uint32_t val) {
    uint32_t addr = (1u << 31)
                  | ((uint32_t)bus  << 16)
                  | ((uint32_t)slot << 11)
                  | ((uint32_t)func << 8)
                  | (off & 0xFCu);
    
    outl(PCI_CFG_ADDR, addr);
    outl(PCI_CFG_DATA, val);
}

uint64_t pci_bar_size(uint8_t bus, uint8_t slot, uint8_t func,
                             int bar_idx, uint32_t raw)
{
    bool is_io = (raw & 0x1u) != 0;
    bool is_64 = !is_io && ((raw & 0x6u) == 0x4u);

    uint32_t orig_lo = pci_cfg_read32(bus, slot, func, 0x10 + 4 * bar_idx);
    uint32_t orig_hi = 0;
    if (is_64 && bar_idx + 1 < 6)
        orig_hi = pci_cfg_read32(bus, slot, func, 0x10 + 4 * (bar_idx + 1));

    pci_cfg_write32(bus, slot, func, 0x10 + 4 * bar_idx, 0xFFFFFFFFu);
    uint32_t mask_lo = pci_cfg_read32(bus, slot, func, 0x10 + 4 * bar_idx);

    uint32_t mask_hi = 0;
    if (is_64 && bar_idx + 1 < 6) {
        pci_cfg_write32(bus, slot, func, 0x10 + 4 * (bar_idx + 1), 0xFFFFFFFFu);
        mask_hi = pci_cfg_read32(bus, slot, func, 0x10 + 4 * (bar_idx + 1));
        pci_cfg_write32(bus, slot, func, 0x10 + 4 * (bar_idx + 1), orig_hi);
    }
    pci_cfg_write32(bus, slot, func, 0x10 + 4 * bar_idx, orig_lo);

    if (is_io) {
        mask_lo &= ~0x3u;
        if (mask_lo == 0) return 0;
        return (uint64_t)((~mask_lo + 1u) & 0xFFFFFFFFu);
    }

    mask_lo &= ~0xFu;
    uint64_t mask = ((uint64_t)mask_hi << 32) | mask_lo;
    if (mask == 0) return 0;
    return ~mask + 1ull;
}

uint64_t pci_bar_address(const device_t *dev, int bar_idx)
{
    if (!dev || bar_idx < 0 || bar_idx >= DRV_MAX_BARS) return 0;
    uint32_t raw = dev->bars[bar_idx];
    if (raw == 0) return 0;
    if (raw & 0x1u) return raw & ~0x3u;
    uint64_t addr = raw & ~0xFULL;
    if (((raw & 0x6u) == 0x4u) && bar_idx + 1 < DRV_MAX_BARS)
        addr |= (uint64_t)dev->bars[bar_idx + 1] << 32;
    return addr;
}

enum device_type pci_classify(uint8_t class_code, uint8_t subclass,
                                     uint8_t prog_if)
{
    switch (class_code) {
    case 0x01:                                   /* Mass Storage */
        if (subclass == 0x08) return DEV_TYPE_NVME;
        if (subclass == 0x06 && prog_if == 0x01) return DEV_TYPE_AHCI;
        break;
    case 0x04:                                   /* Multimedia */
        if (subclass == 0x03) return DEV_TYPE_INTEL_HDA;
        break;
    case 0x0C:                                   /* Serial Bus */
        if (subclass == 0x03) {
            switch (prog_if) {
            case 0x30: return DEV_TYPE_XHCI;
            case 0x20: return DEV_TYPE_EHCI;
            case 0x10: return DEV_TYPE_OHCI;
            case 0x00: return DEV_TYPE_UHCI;
            }
        }
        break;
    }
    return DEV_TYPE_UNKNOWN;
}

int pci_scan_devices(device_t *out, int max)
{
    int n = 0;
    for (int bus = 0; bus < 256 && n < max; bus++) {
        for (int slot = 0; slot < 32 && n < max; slot++) {
            uint32_t vd = pci_cfg_read32((uint8_t)bus, slot, 0, 0x00);
            if (vd == 0xFFFFFFFFu || vd == 0) continue;

            uint8_t header = pci_cfg_read8((uint8_t)bus, slot, 0, 0x0E);
            uint8_t funcs  = (header & 0x80u) ? 8 : 1;

            for (int func = 0; func < funcs && n < max; func++) {
                vd = pci_cfg_read32((uint8_t)bus, slot, func, 0x00);
                if (vd == 0xFFFFFFFFu || vd == 0) continue;

                device_t *d = &out[n];
                memset(d, 0, sizeof(*d));

                d->vendor_id  = (uint16_t)(vd & 0xFFFFu);
                d->product_id = (uint16_t)(vd >> 16);

                uint32_t cr = pci_cfg_read32((uint8_t)bus, slot, func, 0x08);
                d->revision   = (uint8_t)(cr & 0xFFu);
                d->prog_if    = (uint8_t)((cr >>  8) & 0xFFu);
                d->subclass   = (uint8_t)((cr >> 16) & 0xFFu);
                d->class_code = (uint8_t)((cr >> 24) & 0xFFu);

                d->bus     = BUS_PCI;
                d->segment = 0;
                d->bus_num = (uint8_t)bus;
                d->slot    = (uint8_t)slot;
                d->func    = (uint8_t)func;
                d->type    = pci_classify(d->class_code, d->subclass, d->prog_if);

                n++;
            }
        }
    }
    return n;
}

static device_t *pci_create_device(uint8_t bus, uint8_t slot, uint8_t func)
{
    device_t *dev = get_free_slot();
    if (!dev) return NULL;

    uint32_t saved_handle = dev->handle;
    memset(dev, 0, sizeof(*dev));
    dev->handle = saved_handle;

    uint32_t vd       = pci_cfg_read32(bus, slot, func, 0x00);
    uint16_t vendor   = (uint16_t)(vd & 0xFFFFu);
    uint16_t product  = (uint16_t)(vd >> 16);

    uint32_t classrev = pci_cfg_read32(bus, slot, func, 0x08);
    uint8_t revision  = (uint8_t)(classrev & 0xFFu);
    uint8_t prog_if   = (uint8_t)((classrev >> 8)  & 0xFFu);
    uint8_t subclass  = (uint8_t)((classrev >> 16) & 0xFFu);
    uint8_t class_code= (uint8_t)((classrev >> 24) & 0xFFu);

    uint8_t header_type = pci_cfg_read8(bus, slot, func, 0x0E) & 0x7Fu;
    uint8_t irq_pin     = pci_cfg_read8(bus, slot, func, 0x3D);
    uint8_t irq_line    = pci_cfg_read8(bus, slot, func, 0x3C);

    char namebuf[DRV_NAME_MAX];
    stbsp_snprintf(namebuf, sizeof(namebuf),
                   "PCI %02x:%02x.%x %04x:%04x",
                   bus, slot, func, vendor, product);
    dev_set_name(dev, namebuf);

    dev->vendor_id  = vendor;
    dev->product_id = product;
    dev->revision   = revision;
    dev->class_code = class_code;
    dev->subclass   = subclass;
    dev->prog_if    = prog_if;

    dev->bus     = BUS_PCI;
    dev->segment = 0;
    dev->bus_num = bus; 
    dev->slot    = slot;
    dev->func    = func;

    dev->irq = (irq_pin != 0 && irq_line != 0 && irq_line != 0xFF) ? irq_line : 0;

    dev->flags    = 0;
    dev->type     = pci_classify(class_code, subclass, prog_if);
    dev->state    = DEV_STATE_UNINIT;
    dev->ops      = NULL;
    dev->priv     = NULL;
    dev->parent   = NULL;
    dev->refcount = 1;

    for (int i = 0; i < 6; i++)
        dev->bar_size[i] = 0;

    if (header_type == 0x00 || header_type == 0x01) {
        for (int i = 0; i < 6; i++) {
            uint32_t raw = pci_cfg_read32(bus, slot, func, 0x10 + 4 * i);
            dev->bars[i] = raw;
            if (raw == 0) continue;

            bool is_io = (raw & 0x1u) != 0;
            bool is_64 = !is_io && ((raw & 0x6u) == 0x4u);

            dev->bar_size[i] = pci_bar_size(bus, slot, func, i, raw);

            if (is_64 && i + 1 < 6) {
                dev->bars[i + 1]     = pci_cfg_read32(bus, slot, func, 0x10 + 4 * (i + 1));
                dev->bar_size[i + 1] = 0;
                i++;
            }
        }
    }

    kprintf(0, "[DRVF] Found: %s, Type: %d\n\r", namebuf, dev->type);

    return dev;
}

void pdinit_pci(void)
{
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t slot = 0; slot < 32; slot++) {
            uint32_t vd = pci_cfg_read32((uint8_t)bus, slot, 0, 0x00);
            if (vd == 0xFFFFFFFFu || vd == 0) continue;

            uint8_t header = pci_cfg_read8((uint8_t)bus, slot, 0, 0x0E);
            uint8_t funcs  = (header & 0x80u) ? 8 : 1;

            for (uint8_t func = 0; func < funcs; func++) {
                vd = pci_cfg_read32((uint8_t)bus, slot, func, 0x00);
                if (vd == 0xFFFFFFFFu || vd == 0) continue;
                (void)pci_create_device((uint8_t)bus, slot, func);
            }
        }
    }
}

void vdinit_acpi(void) {
    if (dump_of_acpi_request.response == NULL)
        return;

    // VAI: ACPI
    device_t *acpi_device = get_free_slot();
    if (acpi_device == NULL) return;

    dev_set_name(acpi_device, "ACPI0");
    acpi_device->vendor_id = 0;
    acpi_device->product_id = 0x00;
    acpi_device->revision = (uint8_t)dump_of_acpi_request.response->revision;
    acpi_device->class_code = 0x00;
    acpi_device->subclass = 0x00;
    acpi_device->prog_if = 0x00;
    acpi_device->bus = BUS_ACPI;
    acpi_device->segment = 0;
    acpi_device->slot = 0;
    acpi_device->func = 0;

    uint64_t addr = (uint64_t)dump_of_acpi_request.response->address;
    acpi_device->bars[0] = (uint32_t)(addr & 0xFFFFFFFFu);       /* lo 32 */
    acpi_device->bars[1] = (uint32_t)(addr >> 32);               /* hi 32 */

    uint64_t rsdp_size = (dump_of_acpi_request.response->revision >= 2) ? 36 : 20;
    acpi_device->bar_size[0] = rsdp_size;
    acpi_device->bar_size[1] = 0;

    acpi_device->irq = 0;
    acpi_device->flags = DEV_FLAG_VIRTUAL;

    acpi_device->type = DEV_TYPE_ACPI_VIRTUAL;
    acpi_device->state = DEV_STATE_UNINIT;
}

static bool pci_same_dev(const device_t *a, const device_t *b) {
    return a->bus        == BUS_PCI       &&
           b->bus        == BUS_PCI       &&
           a->segment    == b->segment    &&
           a->bus_num    == b->bus_num    &&
           a->slot       == b->slot       &&
           a->func       == b->func       &&
           a->vendor_id  == b->vendor_id  &&
           a->product_id == b->product_id;
}

void pdupdate(void)
{
    static device_t found[DRV_DEVICES_MAX_COUNT];
    static bool     seen[DRV_DEVICES_MAX_COUNT];

    int n = pci_scan_devices(found, DRV_DEVICES_MAX_COUNT);
    if (n <= 0)
        return;
    memset(seen, 0, sizeof(bool) * n);

    for (int i = 0; i < DRV_DEVICES_MAX_COUNT; i++) {
        if (!drvs_des[i])
            continue;

        device_t *d = &drvs[i];
        if (d->bus != BUS_PCI)
            continue;

        bool alive = false;
        for (int j = 0; j < n; j++) {
            if (pci_same_dev(d, &found[j])) {
                seen[j] = true;
                alive   = true;
                break;
            }
        }
        if (alive) {
            d->absent_scans = 0;
            continue;
        }

        /* Устройство временно не видно в скане (D3cold-флаппинг на
           двухкарточных ноутах): не сносим запись сразу, иначе rescan
           пересоздаёт девайс с memset-ом и проба уходит в бесконечную
           серию "Driver probe and start" (см. guard в drvm.c). */
        if (++d->absent_scans < 3)
            continue;

        klog_loginfo("PCI device removed after missed scans: %s (state %d, attempts %u)\n\r",
                     d->name, (int)d->state, d->probe_attempts);

        if (d->ops) {
            if (d->state == DEV_STATE_STARTED && d->ops->stop)
                d->ops->stop(d);
            if (d->ops->remove)
                d->ops->remove(d);
        }

        d->ops   = NULL;
        d->priv  = NULL;
        d->state = DEV_STATE_REMOVED;

        uint32_t saved_handle = d->handle;
        memset(d, 0, sizeof(*d));
        d->handle   = saved_handle;
        drvs_des[i] = false;
    }

    for (int j = 0; j < n; j++) {
        if (seen[j])
            continue;

        device_t *d = pci_create_device(found[j].bus_num,
                                        found[j].slot,
                                        found[j].func);
        if (!d)
            break;

        d->state = DEV_STATE_UNINIT;
    }
}

void drvf_init(void) {
    for (uint64_t i = 0; i < DRV_DEVICES_MAX_COUNT; i++) {
        memset(&drvs[i], 0, sizeof(drvs[i]));
        drvs_des[i] = false;
        drvs[i].handle = i + DRV_MAGIC_NUM;
    }

    // Virtual devices initialization
    // vdinit_acpi();
    // Я устал ломать голову, просто инициализировал uacpi

    // Physical devices initialization
    pdinit_pci();
}
void drvf_foreach(void (*cb)(device_t *d, void *ctx), void *ctx)
{
    for (int i = 0; i < DRV_DEVICES_MAX_COUNT; i++) {
        if (drvs_des[i])
            cb(&drvs[i], ctx);
    }
}

device_t *drvf_by_handle(uint32_t handle)
{
    for (int i = 0; i < DRV_DEVICES_MAX_COUNT; i++) {
        if (drvs_des[i] && drvs[i].handle == handle)
            return &drvs[i];
    }
    return NULL;
}
