/* /sys/bus/pci по стандарту Linux (упрощённо).
 *
 *   bus/pci/devices/<seg>:<bus>:<slot>.<func>/
 *       vendor, device, class, revision, irq, resource
 *       driver -> ../../drivers/<имя>        (только если драйвер привязан)
 *   bus/pci/drivers/<имя>/<адрес>  -> ../../devices/<адрес>
 *
 * Устройство в ctx передаётся по handle (стабилен между сканами), драйвер -
 * по указателю на статическую запись driver_t. resource: по строке на BAR,
 * "начало конец флаги" в hex, как в Linux. Флаги: 0x200 - память,
 * 0x101 - порт ввода-вывода, 0x100000 - 64-битный BAR. */

#include <fs/vfs_virt.h>
#include <drv/drvf.h>
#include <drv/drvm.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>

#define PCI_RES_MEM      0x200ULL
#define PCI_RES_IO       0x101ULL
#define PCI_RES_MEM_64   0x100000ULL

static void pci_addr(const device_t *d, char *buf, size_t sz)
{
    snprintf(buf, sz, "%04x:%02x:%02x.%u", (unsigned)d->segment, (unsigned)d->bus_num,
             (unsigned)d->slot, (unsigned)d->func);
}

/* Живое PCI-устройство по handle или NULL. */
static device_t *pci_dev(void *ctx)
{
    device_t *d = drvf_by_handle((uint32_t)(uintptr_t)ctx);
    if (!d || d->bus != BUS_PCI || d->state == DEV_STATE_REMOVED)
        return NULL;
    return d;
}

struct drv_find {
    const struct driver_ops *ops;
    driver_t *found;
};

static void drv_find_cb(driver_t *drv, void *ctx)
{
    struct drv_find *f = (struct drv_find *)ctx;
    if (f->ops && drv->ops == f->ops)
        f->found = drv;
}

/* Драйвер, привязанный к устройству (сравнение по ops), или NULL. */
static driver_t *driver_of(const device_t *d)
{
    struct drv_find f = { d->ops, NULL };
    if (!d->ops)
        return NULL;
    drvm_foreach(drv_find_cb, &f);
    return f.found;
}

/* ---------- атрибуты устройства ---------- */

static void gen_vendor(struct vfs_virt_out *o, void *ctx)
{
    device_t *d = pci_dev(ctx);
    if (d)
        vfs_virt_printf(o, "0x%04x\n", (unsigned)d->vendor_id);
}

static void gen_device(struct vfs_virt_out *o, void *ctx)
{
    device_t *d = pci_dev(ctx);
    if (d)
        vfs_virt_printf(o, "0x%04x\n", (unsigned)d->product_id);
}

static void gen_class(struct vfs_virt_out *o, void *ctx)
{
    device_t *d = pci_dev(ctx);
    if (d)
        vfs_virt_printf(o, "0x%06x\n",
                        ((unsigned)d->class_code << 16) | ((unsigned)d->subclass << 8) |
                            (unsigned)d->prog_if);
}

static void gen_revision(struct vfs_virt_out *o, void *ctx)
{
    device_t *d = pci_dev(ctx);
    if (d)
        vfs_virt_printf(o, "0x%02x\n", (unsigned)d->revision);
}

static void gen_irq(struct vfs_virt_out *o, void *ctx)
{
    device_t *d = pci_dev(ctx);
    if (d)
        vfs_virt_printf(o, "%u\n", (unsigned)d->irq);
}

static void gen_resource(struct vfs_virt_out *o, void *ctx)
{
    device_t *d = pci_dev(ctx);
    if (!d)
        return;
    for (int i = 0; i < DRV_MAX_BARS; i++) {
        uint32_t raw = d->bars[i];
        if (raw == 0) {
            vfs_virt_puts(o, "0x0000000000000000 0x0000000000000000 0x0000000000000000\n");
            continue;
        }
        unsigned long long start = (unsigned long long)pci_bar_address(d, i);
        unsigned long long size = (unsigned long long)d->bar_size[i];
        unsigned long long end = size ? start + size - 1 : start;
        unsigned long long flags = (raw & 1u) ? PCI_RES_IO : PCI_RES_MEM;
        if (!(raw & 1u) && (raw & 6u) == 4u)
            flags |= PCI_RES_MEM_64;
        vfs_virt_printf(o, "0x%016llx 0x%016llx 0x%016llx\n", start, end, flags);
    }
}

/* Ссылка driver: ../../drivers/<имя>, только если драйвер привязан. */
static int driver_link(char *buf, size_t size, void *ctx)
{
    device_t *d = pci_dev(ctx);
    driver_t *drv = d ? driver_of(d) : NULL;
    int n;
    if (!drv)
        return -ENOENT;
    n = snprintf(buf, size, "../../drivers/%s", drv->name);
    return n < 0 ? -EIO : n;
}

static void pci_dev_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "vendor", gen_vendor, ctx);
    vfs_virt_emit_file(l, "device", gen_device, ctx);
    vfs_virt_emit_file(l, "class", gen_class, ctx);
    vfs_virt_emit_file(l, "revision", gen_revision, ctx);
    vfs_virt_emit_file(l, "irq", gen_irq, ctx);
    vfs_virt_emit_file(l, "resource", gen_resource, ctx);
    {
        device_t *d = pci_dev(ctx);
        if (d && driver_of(d))
            vfs_virt_emit_link(l, "driver", driver_link, ctx);
    }
}

/* ---------- bus/pci/devices ---------- */

static void pci_devices_cb(device_t *d, void *ctx)
{
    struct vfs_virt_lister *l = (struct vfs_virt_lister *)ctx;
    char addr[24];
    if (d->bus != BUS_PCI || d->state == DEV_STATE_UNINIT || d->state == DEV_STATE_REMOVED)
        return;
    pci_addr(d, addr, sizeof(addr));
    vfs_virt_emit_dir(l, addr, pci_dev_list, (void *)(uintptr_t)d->handle);
}

static void pci_devices_list(struct vfs_virt_lister *l, void *ctx)
{
    (void)ctx;
    drvf_foreach(pci_devices_cb, l);
}

/* ---------- bus/pci/drivers ---------- */

/* Ссылка на устройство из каталога драйвера: ../../devices/<адрес>. */
static int dev_link(char *buf, size_t size, void *ctx)
{
    device_t *d = pci_dev(ctx);
    char addr[24];
    int n;
    if (!d)
        return -ENOENT;
    pci_addr(d, addr, sizeof(addr));
    n = snprintf(buf, size, "../../devices/%s", addr);
    return n < 0 ? -EIO : n;
}

struct drv_devs {
    driver_t *drv;
    struct vfs_virt_lister *l;
};

static void drv_devs_cb(device_t *d, void *ctx)
{
    struct drv_devs *c = (struct drv_devs *)ctx;
    char addr[24];
    if (d->bus != BUS_PCI || d->state == DEV_STATE_REMOVED)
        return;
    if (driver_of(d) != c->drv)
        return;
    pci_addr(d, addr, sizeof(addr));
    vfs_virt_emit_link(c->l, addr, dev_link, (void *)(uintptr_t)d->handle);
}

struct drv_check {
    const driver_t *want;
    int ok;
};

static void drv_check_cb(driver_t *drv, void *ctx)
{
    struct drv_check *c = (struct drv_check *)ctx;
    if (drv == c->want)
        c->ok = 1;
}

/* Драйвер из ctx, если он всё ещё зарегистрирован, иначе NULL. */
static driver_t *driver_valid(void *ctx)
{
    struct drv_check c = { (const driver_t *)ctx, 0 };
    drvm_foreach(drv_check_cb, &c);
    return c.ok ? (driver_t *)ctx : NULL;
}

static void drv_dir_list(struct vfs_virt_lister *l, void *ctx)
{
    struct drv_devs c;
    c.drv = driver_valid(ctx);
    c.l = l;
    if (c.drv)
        drvf_foreach(drv_devs_cb, &c);
}

static void pci_drivers_cb(driver_t *drv, void *ctx)
{
    struct vfs_virt_lister *l = (struct vfs_virt_lister *)ctx;
    vfs_virt_emit_dir(l, drv->name, drv_dir_list, drv);
}

static void pci_drivers_list(struct vfs_virt_lister *l, void *ctx)
{
    (void)ctx;
    drvm_foreach(pci_drivers_cb, l);
}

void vfs_sysfs_pci_register(void)
{
    vfs_virt_dir(VIRT_FS_SYS, "bus/pci/devices", pci_devices_list, NULL);
    vfs_virt_dir(VIRT_FS_SYS, "bus/pci/drivers", pci_drivers_list, NULL);
}
