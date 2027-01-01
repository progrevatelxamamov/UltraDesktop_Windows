/* /sys/class/graphics и /sys/class/rtc по стандарту Linux (упрощённо).
 *
 *   class/graphics/fb0/   загрузочный фреймбуфер (есть, если он передан загрузчиком)
 *       name, bits_per_pixel, virtual_size (ширина,высота), stride (байт в строке)
 *   class/rtc/rtc0/       часы реального времени
 *       name, date (ГГГГ-ММ-ДД), time (ЧЧ:ММ:СС, UTC), since_epoch (секунды)
 *
 * Значения rtc0 берутся из системного времени, которое инициализируется
 * из RTC при старте; это не прямое чтение CMOS на каждый запрос. */

#include <fs/vfs_virt.h>
#include <limine.h>
#include <services/globaltimeservice.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>

extern struct limine_framebuffer *boot_framebuffer(void);

static void gen_fb_name(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    vfs_virt_puts(o, "limine\n");
}

static void gen_fb_bpp(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    struct limine_framebuffer *fb = boot_framebuffer();
    if (fb)
        vfs_virt_printf(o, "%u\n", (unsigned)fb->bpp);
}

static void gen_fb_vsize(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    struct limine_framebuffer *fb = boot_framebuffer();
    if (fb)
        vfs_virt_printf(o, "%llu,%llu\n", (unsigned long long)fb->width,
                        (unsigned long long)fb->height);
}

static void gen_fb_stride(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    struct limine_framebuffer *fb = boot_framebuffer();
    if (fb)
        vfs_virt_printf(o, "%llu\n", (unsigned long long)fb->pitch);
}

static void fb_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "name", gen_fb_name, ctx);
    vfs_virt_emit_file(l, "bits_per_pixel", gen_fb_bpp, ctx);
    vfs_virt_emit_file(l, "virtual_size", gen_fb_vsize, ctx);
    vfs_virt_emit_file(l, "stride", gen_fb_stride, ctx);
}

static void graphics_list(struct vfs_virt_lister *l, void *ctx)
{
    (void)ctx;
    if (boot_framebuffer())
        vfs_virt_emit_dir(l, "fb0", fb_list, NULL);
}

/* ---------- RTC ---------- */

static void gen_rtc_name(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    vfs_virt_puts(o, "rtc_cmos\n");
}

static void gen_rtc_date(struct vfs_virt_out *o, void *ctx)
{
    time_tm_t tm;
    (void)ctx;
    time_epoch_to_tm(time_get_realtime_epoch_sec(), 0, &tm);
    vfs_virt_printf(o, "%04d-%02d-%02d\n", (int)tm.year, (int)tm.month, (int)tm.day);
}

static void gen_rtc_time(struct vfs_virt_out *o, void *ctx)
{
    time_tm_t tm;
    (void)ctx;
    time_epoch_to_tm(time_get_realtime_epoch_sec(), 0, &tm);
    vfs_virt_printf(o, "%02d:%02d:%02d\n", (int)tm.hour, (int)tm.min, (int)tm.sec);
}

static void gen_rtc_since(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    vfs_virt_printf(o, "%lld\n", (long long)time_get_realtime_epoch_sec());
}

static void rtc_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "name", gen_rtc_name, ctx);
    vfs_virt_emit_file(l, "date", gen_rtc_date, ctx);
    vfs_virt_emit_file(l, "time", gen_rtc_time, ctx);
    vfs_virt_emit_file(l, "since_epoch", gen_rtc_since, ctx);
}

static void rtc_class_list(struct vfs_virt_lister *l, void *ctx)
{
    (void)ctx;
    vfs_virt_emit_dir(l, "rtc0", rtc_list, NULL);
}

void vfs_sysfs_misc_register(void)
{
    vfs_virt_dir(VIRT_FS_SYS, "class/graphics", graphics_list, NULL);
    vfs_virt_dir(VIRT_FS_SYS, "class/rtc", rtc_class_list, NULL);
}
