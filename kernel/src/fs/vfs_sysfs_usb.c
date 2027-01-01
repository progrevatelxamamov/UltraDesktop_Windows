/* /sys/bus/usb/devices по стандарту Linux (упрощённо).
 *
 *   bus/usb/devices/<шина>-<адрес>/
 *       idVendor, idProduct, bcdDevice, bDeviceClass  (hex, как в Linux)
 *       busnum, devnum, speed (Мбит/с: 1.5, 12, 480, 5000, 10000)
 *
 * Номер шины - порядковый номер контроллера в списке usb_hcs (с 1), адрес -
 * адрес устройства на шине. В ctx передаётся указатель на usbdev_t, перед
 * каждым чтением он проверяется по дереву контроллеров: отключённое
 * устройство даёт пустые файлы, а не обращение к освобождённой памяти. */

#include <fs/vfs_virt.h>
#include <usb/usb.h>
#include <stb.h>
#include <stdint.h>
#include <stddef.h>

extern hci_t *usb_hcs;

#define USB_MAX_ADDR 127

/* Находит usbdev_t в дереве контроллеров. Возвращает его и номер шины (с 1). */
static usbdev_t *usb_valid(void *ctx, unsigned *bus_out)
{
    unsigned bus = 0;
    for (hci_t *hc = usb_hcs; hc; hc = hc->next) {
        bus++;
        for (int a = 1; a <= USB_MAX_ADDR; a++) {
            if (hc->devices[a] == (usbdev_t *)ctx) {
                if (bus_out)
                    *bus_out = bus;
                return hc->devices[a];
            }
        }
    }
    return NULL;
}

static const device_descriptor_t *usb_desc(void *ctx)
{
    usbdev_t *d = usb_valid(ctx, NULL);
    return (d && d->descriptor) ? d->descriptor : NULL;
}

static void gen_vendor(struct vfs_virt_out *o, void *ctx)
{
    const device_descriptor_t *desc = usb_desc(ctx);
    if (desc)
        vfs_virt_printf(o, "%04x\n", (unsigned)desc->idVendor);
}

static void gen_product(struct vfs_virt_out *o, void *ctx)
{
    const device_descriptor_t *desc = usb_desc(ctx);
    if (desc)
        vfs_virt_printf(o, "%04x\n", (unsigned)desc->idProduct);
}

static void gen_bcd(struct vfs_virt_out *o, void *ctx)
{
    const device_descriptor_t *desc = usb_desc(ctx);
    if (desc)
        vfs_virt_printf(o, "%04x\n", (unsigned)desc->bcdDevice);
}

static void gen_class(struct vfs_virt_out *o, void *ctx)
{
    const device_descriptor_t *desc = usb_desc(ctx);
    if (desc)
        vfs_virt_printf(o, "%02x\n", (unsigned)desc->bDeviceClass);
}

static void gen_busnum(struct vfs_virt_out *o, void *ctx)
{
    unsigned bus = 0;
    if (usb_valid(ctx, &bus))
        vfs_virt_printf(o, "%u\n", bus);
}

static void gen_devnum(struct vfs_virt_out *o, void *ctx)
{
    usbdev_t *d = usb_valid(ctx, NULL);
    if (d)
        vfs_virt_printf(o, "%d\n", d->address);
}

static void gen_speed(struct vfs_virt_out *o, void *ctx)
{
    usbdev_t *d = usb_valid(ctx, NULL);
    if (!d)
        return;
    switch (d->speed) {
    case LOW_SPEED:        vfs_virt_puts(o, "1.5\n"); break;
    case FULL_SPEED:       vfs_virt_puts(o, "12\n"); break;
    case HIGH_SPEED:       vfs_virt_puts(o, "480\n"); break;
    case SUPER_SPEED:      vfs_virt_puts(o, "5000\n"); break;
    case SUPER_SPEED_PLUS: vfs_virt_puts(o, "10000\n"); break;
    default:               vfs_virt_puts(o, "unknown\n"); break;
    }
}

static void usb_dev_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "idVendor", gen_vendor, ctx);
    vfs_virt_emit_file(l, "idProduct", gen_product, ctx);
    vfs_virt_emit_file(l, "bcdDevice", gen_bcd, ctx);
    vfs_virt_emit_file(l, "bDeviceClass", gen_class, ctx);
    vfs_virt_emit_file(l, "busnum", gen_busnum, ctx);
    vfs_virt_emit_file(l, "devnum", gen_devnum, ctx);
    vfs_virt_emit_file(l, "speed", gen_speed, ctx);
}

static void usb_devices_list(struct vfs_virt_lister *l, void *ctx)
{
    unsigned bus = 0;
    (void)ctx;
    for (hci_t *hc = usb_hcs; hc; hc = hc->next) {
        bus++;
        for (int a = 1; a <= USB_MAX_ADDR; a++) {
            usbdev_t *d = hc->devices[a];
            char name[16];
            if (!d)
                continue;
            stbsp_snprintf(name, sizeof(name), "%u-%d", bus, d->address);
            vfs_virt_emit_dir(l, name, usb_dev_list, d);
        }
    }
}

void vfs_sysfs_usb_register(void)
{
    vfs_virt_dir(VIRT_FS_SYS, "bus/usb/devices", usb_devices_list, NULL);
}
