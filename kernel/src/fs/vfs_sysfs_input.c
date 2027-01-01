/* /sys/class/input по стандарту Linux (упрощённо).
 *
 *   class/input/input<N>/   N - порядковый номер в списке inout
 *       name                  модель устройства (например "Standard PS/2 Keyboard")
 *       capabilities/ev       битовая маска поддерживаемых типов событий (hex, как в Linux)
 *
 * Маска вычисляется из типа устройства: клавиатура - SYN|KEY|MSC|LED,
 * мышь и тачпад - SYN|KEY|REL, джойстик и планшет - SYN|KEY|ABS.
 * В ctx передаётся указатель на inout_device_t, перед каждым чтением он
 * сверяется со списком inout_device_list(). */

#include <fs/vfs_virt.h>
#include <services/inoutservice.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>

static inout_device_t *input_valid(void *ctx)
{
    inout_device_t *want = (inout_device_t *)ctx;
    for (inout_device_t *d = inout_device_list(); d; d = d->next)
        if (d == want)
            return d;
    return NULL;
}

static unsigned long long ev_mask(const inout_device_t *d)
{
    unsigned long long syn = 1ULL << EV_SYN;
    unsigned long long key = 1ULL << EV_KEY;
    switch (d->type) {
    case INOUT_DEV_KEYBOARD:
        return syn | key | (1ULL << EV_MSC) | (1ULL << EV_LED);
    case INOUT_DEV_MOUSE:
        return syn | key | (1ULL << EV_REL);
    case INOUT_DEV_TOUCHPAD:
    case INOUT_DEV_TABLET:
        return syn | key | (1ULL << EV_REL) | (1ULL << EV_ABS);
    case INOUT_DEV_JOYSTICK:
        return syn | key | (1ULL << EV_ABS);
    default:
        return syn | key;
    }
}

static void gen_name(struct vfs_virt_out *o, void *ctx)
{
    const inout_device_t *d = input_valid(ctx);
    if (d)
        vfs_virt_printf(o, "%s\n", d->model[0] ? d->model : "Generic");
}

static void gen_ev(struct vfs_virt_out *o, void *ctx)
{
    const inout_device_t *d = input_valid(ctx);
    if (d)
        vfs_virt_printf(o, "%llx\n", ev_mask(d));
}

static void input_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "name", gen_name, ctx);
    vfs_virt_emit_file(l, "capabilities/ev", gen_ev, ctx);
}

static void input_class_list(struct vfs_virt_lister *l, void *ctx)
{
    inout_device_t *d;
    unsigned idx = 0;
    (void)ctx;
    for (d = inout_device_list(); d; d = d->next, idx++) {
        char name[16];
        snprintf(name, sizeof(name), "input%u", idx);
        vfs_virt_emit_dir(l, name, input_list, d);
    }
}

void vfs_sysfs_input_register(void)
{
    vfs_virt_dir(VIRT_FS_SYS, "class/input", input_class_list, NULL);
}
