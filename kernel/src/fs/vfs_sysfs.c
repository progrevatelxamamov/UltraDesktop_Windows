/* Содержимое /sys через API vfs_virt.
 *
 * Сейчас: devices/system/cpu/{online,present}, block/<диск>/ (size, ro,
 * device/model, queue/logical_block_size). Батарея и адаптер питания
 * регистрируются драйвером (battery_sysfs_register).
 *
 * Диски ссылаются по disk->id, а не по указателю: диск может исчезнуть
 * во время работы, тогда файлы просто пустые. */

#include <fs/vfs.h>
#include <fs/vfs_virt.h>
#include <services/diskservice.h>
#include <services/hal_apic.h>
#include <services/battery.h>
#include <stb.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>

/* devices/system/cpu: online/present и каталоги cpu<N>. ctx - номер CPU
 * (или CPU_NONE для файлов верхнего уровня). */
#define CPU_NONE ((uintptr_t)-1)

static void gen_cpu_range(struct vfs_virt_out *o, void *ctx)
{
    unsigned n = (unsigned)g_lapic_count;
    (void)ctx;
    if (n <= 1)
        vfs_virt_puts(o, "0\n");
    else
        vfs_virt_printf(o, "0-%u\n", n - 1);
}

/* Все CPU из списка LAPIC считаем онлайн: ядро поднимает их при старте. */
static void gen_cpu_online_one(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    vfs_virt_puts(o, "1\n");
}

static void cpu_one_list(struct vfs_virt_lister *l, void *ctx)
{
    /* cpu0 в Linux не имеет online: его нельзя выключить. */
    if ((uintptr_t)ctx != 0)
        vfs_virt_emit_file(l, "online", gen_cpu_online_one, ctx);
}

static void cpu_root_list(struct vfs_virt_lister *l, void *ctx)
{
    unsigned n = (unsigned)g_lapic_count;
    (void)ctx;
    vfs_virt_emit_file(l, "online", gen_cpu_range, (void *)CPU_NONE);
    vfs_virt_emit_file(l, "present", gen_cpu_range, (void *)CPU_NONE);
    for (unsigned i = 0; i < (n ? n : 1); i++) {
        char name[16];
        snprintf(name, sizeof(name), "cpu%u", i);
        vfs_virt_emit_dir(l, name, cpu_one_list, (void *)(uintptr_t)i);
    }
}

/* ---------- блочные устройства ---------- */

struct disk_snap {
    uint32_t want_id;
    int found;
    uint64_t sectors;
    uint32_t sector_size;
    int read_only;
    char model[DISK_MODEL_MAX];
};

static void disk_snap_cb(disk_t *d, void *ctx)
{
    struct disk_snap *s = (struct disk_snap *)ctx;
    if (s->found || d->id != s->want_id)
        return;
    s->found = 1;
    s->sectors = d->sectors;
    s->sector_size = d->sector_size;
    s->read_only = d->read_only ? 1 : 0;
    strncpy(s->model, d->model, sizeof(s->model) - 1);
    s->model[sizeof(s->model) - 1] = '\0';
}

static struct disk_snap snap_disk(uint32_t id)
{
    struct disk_snap s;
    memset(&s, 0, sizeof(s));
    s.want_id = id;
    disk_foreach(disk_snap_cb, &s);
    return s;
}

static void gen_blk_size(struct vfs_virt_out *o, void *ctx)
{
    struct disk_snap s = snap_disk((uint32_t)(uintptr_t)ctx);
    if (!s.found)
        return;
    /* /sys/block/<dev>/size - в секторах по 512 байт */
    vfs_virt_printf(o, "%llu\n",
                    (unsigned long long)(s.sectors * (uint64_t)s.sector_size / 512ULL));
}

static void gen_blk_ro(struct vfs_virt_out *o, void *ctx)
{
    struct disk_snap s = snap_disk((uint32_t)(uintptr_t)ctx);
    if (s.found)
        vfs_virt_printf(o, "%d\n", s.read_only);
}

static void gen_blk_model(struct vfs_virt_out *o, void *ctx)
{
    struct disk_snap s = snap_disk((uint32_t)(uintptr_t)ctx);
    if (s.found)
        vfs_virt_printf(o, "%s\n", s.model);
}

static void gen_blk_lbs(struct vfs_virt_out *o, void *ctx)
{
    struct disk_snap s = snap_disk((uint32_t)(uintptr_t)ctx);
    if (s.found)
        vfs_virt_printf(o, "%u\n", s.sector_size);
}

static void blk_queue_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "logical_block_size", gen_blk_lbs, ctx);
    vfs_virt_emit_file(l, "physical_block_size", gen_blk_lbs, ctx);
}

static void blk_device_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "model", gen_blk_model, ctx);
}

static void blk_disk_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "size", gen_blk_size, ctx);
    vfs_virt_emit_file(l, "ro", gen_blk_ro, ctx);
    vfs_virt_emit_dir(l, "device", blk_device_list, ctx);
    vfs_virt_emit_dir(l, "queue", blk_queue_list, ctx);
}

static void blk_root_cb(disk_t *d, void *ctx)
{
    struct vfs_virt_lister *l = (struct vfs_virt_lister *)ctx;
    vfs_virt_emit_dir(l, d->name, blk_disk_list, (void *)(uintptr_t)d->id);
}

static void blk_root_list(struct vfs_virt_lister *l, void *ctx)
{
    (void)ctx;
    disk_foreach(blk_root_cb, l);
}

/* Подсистемы: каждая в своём файле. */
void vfs_sysfs_pci_register(void);
void vfs_sysfs_net_register(void);
void vfs_sysfs_misc_register(void);
void vfs_sysfs_input_register(void);
void vfs_sysfs_usb_register(void);
void vfs_sysfs_drm_register(void);

void vfs_sysfs_register(void)
{
    vfs_virt_dir(VIRT_FS_SYS, "devices/system/cpu", cpu_root_list, NULL);
    vfs_virt_dir(VIRT_FS_SYS, "block", blk_root_list, NULL);
    battery_sysfs_register();
    vfs_sysfs_pci_register();
    vfs_sysfs_net_register();
    vfs_sysfs_misc_register();
    vfs_sysfs_input_register();
    vfs_sysfs_usb_register();
    vfs_sysfs_drm_register();
}
