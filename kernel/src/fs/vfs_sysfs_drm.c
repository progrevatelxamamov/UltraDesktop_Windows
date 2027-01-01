/* /sys/class/drm по стандарту Linux (упрощённо).
 *
 *   class/drm/card<N>/
 *       name                    имя устройства DRM
 *       card<N>-<коннектор>/
 *           status              connected / disconnected
 *           modes               по строке на режим: ШИРИНAxВЫСОТА (например 1920x1080)
 *
 * Видеокарты NVIDIA и Intel регистрируются в drm, поэтому попадают сюда.
 * В ctx передаётся индекс устройства (и коннектора), а не указатель: перед
 * каждым чтением устройство заново ищется по индексу через drm_get_device. */

#include <fs/vfs_virt.h>
#include <drm/drm.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>

/* Кодирование ctx: индекс устройства в старших битах, индекс коннектора в
 * младших 8 битах (для каталога карты коннектор не нужен, там 0xFF). */
#define DRM_CONN_NONE 0xFFu

static void *drm_ctx(int dev, unsigned conn)
{
    return (void *)(uintptr_t)(((uintptr_t)(unsigned)dev << 8) | (uintptr_t)(conn & 0xFFu));
}

static struct drm_device *drm_dev_of(void *ctx)
{
    int idx = (int)((uintptr_t)ctx >> 8);
    return drm_get_device(idx);
}

static const struct drm_connector_info *drm_conn_of(void *ctx)
{
    struct drm_device *d = drm_dev_of(ctx);
    unsigned c = (unsigned)((uintptr_t)ctx & 0xFFu);
    if (!d || c == DRM_CONN_NONE || (int)c >= d->connector_count)
        return NULL;
    return &d->connectors[c];
}

static void gen_card_name(struct vfs_virt_out *o, void *ctx)
{
    struct drm_device *d = drm_dev_of(ctx);
    if (d)
        vfs_virt_printf(o, "%s\n", d->name);
}

static void gen_status(struct vfs_virt_out *o, void *ctx)
{
    const struct drm_connector_info *c = drm_conn_of(ctx);
    if (c)
        vfs_virt_puts(o, c->connected ? "connected\n" : "disconnected\n");
}

static void gen_modes(struct vfs_virt_out *o, void *ctx)
{
    const struct drm_connector_info *c = drm_conn_of(ctx);
    if (!c)
        return;
    for (int i = 0; i < c->mode_count && i < DRM_MAX_MODES; i++)
        vfs_virt_printf(o, "%ux%u\n", (unsigned)c->modes[i].width,
                        (unsigned)c->modes[i].height);
}

static void conn_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "status", gen_status, ctx);
    vfs_virt_emit_file(l, "modes", gen_modes, ctx);
}

static void card_list(struct vfs_virt_lister *l, void *ctx)
{
    struct drm_device *d = drm_dev_of(ctx);
    if (!d)
        return;
    vfs_virt_emit_file(l, "name", gen_card_name, ctx);
    for (int c = 0; c < d->connector_count && c < DRM_MAX_CONNECTORS; c++) {
        char name[48];
        snprintf(name, sizeof(name), "card%d-%s", d->index, d->connectors[c].name);
        vfs_virt_emit_dir(l, name, conn_list, drm_ctx(d->index, (unsigned)c));
    }
}

static void drm_class_list(struct vfs_virt_lister *l, void *ctx)
{
    int n = drm_device_count();
    (void)ctx;
    for (int i = 0; i < n; i++) {
        struct drm_device *d = drm_get_device(i);
        char name[16];
        if (!d)
            continue;
        snprintf(name, sizeof(name), "card%d", d->index);
        vfs_virt_emit_dir(l, name, card_list, drm_ctx(d->index, DRM_CONN_NONE));
    }
}

void vfs_sysfs_drm_register(void)
{
    vfs_virt_dir(VIRT_FS_SYS, "class/drm", drm_class_list, NULL);
}
