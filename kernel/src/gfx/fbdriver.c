/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - вывод заднего буфера менеджера на экраны.
 *
 * CardBlit: если NVIDIA зажгла свои экраны, презент идёт в кадры VRAM
 * копировщиком CE (nvidia_ce_blit), а не процессором; при выключенном
 * копировщике или маленькой повреждённой области - построчно memcpy.
 * Два монитора: виртуальный рабочий стол WM = оба экрана встык
 * (первый слева, второй справа, верхняя кромка общая), present режет
 * damage-прямоугольник по каждому выходу. Выходы пробуются в порядке:
 * NVIDIA, Intel iGPU (GOP-кадры), иначе один Limine-кадр (маски каналов).
 * Холодный запуск NVIDIA (головка 0 тёмная, GOP на Intel) панель не
 * вытесняет: панель Intel/GOP остаётся первым выходом, внешний экран
 * добавляется вторым.
 */
#include <gfx/wm.h>
#include <gfx/ssfn.h>
#include <gfx/shell.h>
#include <limine.h>
#include <fs/vfs.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <services/inoutservice.h>
#include <drv/nvidia.h>
#include <drv/intel.h>
#include <mm/pmm.h>
#include <stb.h>

extern struct limine_framebuffer *boot_framebuffer(void);

#define UD_MAX_OUTPUTS 2

typedef struct {
    volatile uint8_t *mem; /* кадр в VRAM или адрес Limine-кадра */
    int w, h;
    int pitch; /* байт на строку */
    int xoff;  /* левый край в виртуальном рабочем столе */
    bool ea;   /* NVIDIA VRAM: доступен CardBlit (CE) */
    bool bgra; /* кадр в XRGB8888/BGRA: быстрый путь без конверсии каналов */
    bool swaprb; /* кадр BGRx8888: present меняет R и B местами */
} ud_output_t;

static ud_output_t g_out[UD_MAX_OUTPUTS];
static int g_out_count;
static struct limine_framebuffer *g_fb;
static bool g_fast_bgra;
static bool g_mirror; /* второй выход - масштабированная копия первого */

/* Шрифт SSFN 2.0: внешний osdata/fonts/default.sfn (SFN2) или встроенный. */
static ud_font_t g_font;
static uint8_t *g_font_buf;
static bool g_font_ready;

struct ud_mnt_list {
    char names[16][64];
    int count;
};

static int ud_mnt_filldir(void *ctx, const char *name, unsigned int name_len,
                          vfs_ino_t ino, uint32_t type, uint64_t pos)
{
    struct ud_mnt_list *l = (struct ud_mnt_list *)ctx;
    (void)ino;
    (void)pos;
    if (type != DT_DIR || l->count >= 16)
        return 0;
    if (name_len >= sizeof(l->names[0]))
        name_len = sizeof(l->names[0]) - 1;
    memcpy(l->names[l->count], name, name_len);
    l->names[l->count][name_len] = 0;
    if (strcmp(l->names[l->count], ".") && strcmp(l->names[l->count], ".."))
        ++l->count;
    return 0;
}

static void load_font(void)
{
    static const char *prefixes[] = {"", "/osdata"};
    char path[160];
    size_t i;
    struct ud_mnt_list l;
    int dfd;
    if (g_font_ready)
        return;
    g_font_ready = true; /* один раз за загрузку; буфер живёт вечно */
    for (i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        path[0] = 0;
        strcat(path, prefixes[i]);
        strcat(path, "/fonts/default.sfn");
        if (ud_font_load_file(path, &g_font, &g_font_buf))
            return;
    }
    memset(&l, 0, sizeof(l));
    dfd = vfs_open("/mnt", O_RDONLY | O_DIRECTORY, 0);
    if (dfd >= 0) {
        vfs_iterate(dfd, &l, ud_mnt_filldir);
        vfs_close(dfd);
        for (i = 0; (int)i < l.count; i++) {
            path[0] = 0;
            strcat(path, "/mnt/");
            strcat(path, l.names[i]);
            strcat(path, "/fonts/default.sfn");
            if (ud_font_load_file(path, &g_font, &g_font_buf))
                return;
        }
    }
    ud_font_use_default(&g_font);
}

static uint32_t fb_channel(uint32_t value8, int mask_size, int mask_shift)
{
    uint32_t max = mask_size >= 32 ? 0xFFFFFFFFu : ((1u << mask_size) - 1u);
    return ((value8 * max / 255u) << mask_shift);
}

static int imax(int a, int b) { return a > b ? a : b; }
static int imin(int a, int b) { return a < b ? a : b; }

/* Один выход: клип damage-прямоугольника под этот экран и вывод. */
static void present_output(const ud_output_t *o, const ud_surface *back,
                           ud_rect rect)
{
    int cx0 = imax(rect.x, o->xoff);
    int cx1 = imin(rect.x + rect.w, o->xoff + o->w);
    int cy0 = imax(rect.y, 0);
    int cy1 = imin(rect.y + rect.h, o->h);
    int lx, w, h, y;
    if (cx1 <= cx0 || cy1 <= cy0)
        return;
    lx = cx0 - o->xoff;
    w = cx1 - cx0;
    h = cy1 - cy0;

    if (o->ea && nvidia_ce_present_on()) {
        /* CardBlit: задний буфер лежит в физ. памяти непрерывно (malloc-
           блок), CE копирует строки целиком; источник - физ. адрес. */
        const uint32_t *src = back->px + (size_t)cy0 * (size_t)back->stride + cx0;
        uint64_t src_phys = (uint64_t)(uintptr_t)src - pmm_get_hhdmoffset();
        volatile uint8_t *dst = o->mem + (size_t)cy0 * (size_t)o->pitch +
                                (size_t)lx * 4u;
        if (nvidia_ce_blit(dst, (uint32_t)o->pitch, src_phys,
                           (uint32_t)back->stride * 4u, (uint32_t)w * 4u,
                           (uint32_t)h))
            return;
        /* копировщик отказался/выпал - падаем в CPU ниже */
    }

    for (y = cy0; y < cy1; y++) {
        uint8_t *dst_row = (uint8_t *)o->mem + (size_t)y * (size_t)o->pitch;
        const uint32_t *src_row = back->px + (size_t)y * (size_t)back->stride + cx0;
        uint32_t *dst = (uint32_t *)(dst_row + (size_t)lx * 4u);
        int x;
        if (o->ea || o->bgra || g_fast_bgra) {
            for (x = 0; x < w; x++)
                dst[x] = src_row[x] | 0xFF000000u;
        } else if (o->swaprb) {
            for (x = 0; x < w; x++) {
                uint32_t p = src_row[x];
                dst[x] = (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) |
                         ((p >> 16) & 0xFFu) | 0xFF000000u;
            }
        } else {
            for (x = 0; x < w; x++) {
                uint32_t p = src_row[x];
                dst[x] = fb_channel((p >> 16) & 0xFFu, g_fb->red_mask_size,
                                     g_fb->red_mask_shift)
                       | fb_channel((p >> 8) & 0xFFu, g_fb->green_mask_size,
                                     g_fb->green_mask_shift)
                       | fb_channel(p & 0xFFu, g_fb->blue_mask_size,
                                     g_fb->blue_mask_shift);
            }
        }
    }
}

/* Зеркалирование: повреждённый кусок первого экрана масштабируется
 * (nearest) на второй выход - дублирование экрана монитор-в-монитор. */
static void present_mirror_output(const ud_output_t *dst,
                                  const ud_surface *back, ud_rect rect)
{
    const ud_output_t *srcm = &g_out[0];
    int sx0, sx1, sy0, sy1, dx0, dx1, dy0, dy1, x, y;
    if (g_out_count < 2 || dst != &g_out[1])
        return;
    sx0 = imax(rect.x, srcm->xoff);
    sx1 = imin(rect.x + rect.w, srcm->xoff + srcm->w);
    sy0 = imax(rect.y, 0);
    sy1 = imin(rect.y + rect.h, srcm->h);
    if (sx1 <= sx0 || sy1 <= sy0)
        return;
    dx0 = (sx0 - srcm->xoff) * dst->w / srcm->w;
    dx1 = imax(dx0 + 1, (sx1 - srcm->xoff) * dst->w / srcm->w);
    dy0 = sy0 * dst->h / srcm->h;
    dy1 = imax(dy0 + 1, sy1 * dst->h / srcm->h);
    if (dx1 > dst->w)
        dx1 = dst->w;
    if (dy1 > dst->h)
        dy1 = dst->h;
    for (y = dy0; y < dy1; y++) {
        int src_y = sy0 + (y - dy0) * (sy1 - sy0) / (dy1 - dy0);
        const uint32_t *srow = back->px + (size_t)src_y * (size_t)back->stride;
        uint32_t *drow = (uint32_t *)((uint8_t *)dst->mem +
                                      (size_t)y * (size_t)dst->pitch);
        for (x = dx0; x < dx1; x++) {
            int src_x = sx0 + (x - dx0) * (sx1 - sx0) / (dx1 - dx0);
            uint32_t p = srow[src_x];
            if (dst->ea || dst->bgra || g_fast_bgra) {
                drow[x] = p | 0xFF000000u;
            } else if (dst->swaprb) {
                drow[x] = (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) |
                          ((p >> 16) & 0xFFu) | 0xFF000000u;
            } else if (g_fb) {
                drow[x] = fb_channel((p >> 16) & 0xFFu, g_fb->red_mask_size,
                                     g_fb->red_mask_shift)
                       | fb_channel((p >> 8) & 0xFFu, g_fb->green_mask_size,
                                    g_fb->green_mask_shift)
                       | fb_channel(p & 0xFFu, g_fb->blue_mask_size,
                                    g_fb->blue_mask_shift);
            } else {
                drow[x] = p | 0xFF000000u;
            }
        }
    }
}

static void present_all(void *ctx, const ud_surface *back, ud_rect rect)
{
    int i;
    (void)ctx;
    for (i = 0; i < g_out_count; i++) {
        if (g_mirror && i == 1)
            present_mirror_output(&g_out[i], back, rect);
        else
            present_output(&g_out[i], back, rect);
    }
}

void udgfx_set_mirror(bool on)
{
    if (g_out_count < 2)
        on = false;
    g_mirror = on;
}

bool udgfx_mirror(void)
{
    return g_mirror;
}

/* Добавка выхода в общий список: xoff - суммарная ширина предыдущих. */
static bool add_output(volatile uint8_t *mem, int w, int h, int pitch, bool ea,
                       bool swaprb, bool bgra)
{
    ud_output_t *o;
    int xoff = 0, i;
    if (!mem || !w || !h || g_out_count >= UD_MAX_OUTPUTS)
        return false;
    for (i = 0; i < g_out_count; i++)
        xoff += g_out[i].w;
    o = &g_out[g_out_count++];
    o->mem = mem;
    o->w = w;
    o->h = h;
    o->pitch = pitch;
    o->xoff = xoff;
    o->ea = ea;
    o->swaprb = swaprb;
    o->bgra = bgra;
    return true;
}

/* Кадр прошивки (GOP): панель, которую несёт не наш видеодрайверный путь. */
static bool add_bootfb_output(void)
{
    g_fb = boot_framebuffer();
    if (!g_fb || !g_fb->address || g_fb->bpp != 32)
        return false;
    g_fast_bgra = g_fb->red_mask_size == 8 && g_fb->red_mask_shift == 16 &&
                  g_fb->green_mask_size == 8 && g_fb->green_mask_shift == 8 &&
                  g_fb->blue_mask_size == 8 && g_fb->blue_mask_shift == 0;
    return add_output((volatile uint8_t *)g_fb->address, (int)g_fb->width,
                      (int)g_fb->height, (int)g_fb->pitch, false, false, false);
}

/* Холодный внешний экран NVIDIA (головка 0, кадр NV_VRAM_FIRST) вдобавок
 * к уже стоящим выходам (панель Intel/GOP остаётся первой). */
static bool append_nvidia_cold(void)
{
    uint32_t w = 0, h = 0;
    volatile uint8_t *f = nvidia_first_fb(&w, &h);
    if (!f || !w || !h || !add_output(f, (int)w, (int)h, (int)w * 4, true,
                                      false, false))
        return false;
    kprintf(0, "[gfx] + внешний экран NVIDIA %ux%u (холодная головка 0)\r\n", w, h);
    return true;
}

/* Выходы: NVIDIA-экраны, если зажжены, иначе кадр Limine. Холодный запуск
 * NVIDIA (головка 0 была тёмной: GOP на Intel) панель не вытесняет, а
 * добавляется к ней вторым выходом. */
static int probe_outputs(void)
{
    uint32_t w1 = 0, h1 = 0, w2 = 0, h2 = 0;
    volatile uint8_t *first = NULL, *second = NULL;
    bool nv_lit = nvidia_disp_lit();
    bool nv_cold = nv_lit && nvidia_disp_cold();
    memset(g_out, 0, sizeof(g_out));
    g_out_count = 0;
    if (nv_lit && !nv_cold) {
        first = nvidia_first_fb(&w1, &h1);
        second = nvidia_second_fb(&w2, &h2);
    }
    if (first && w1 && h1) {
        add_output(first, (int)w1, (int)h1, (int)w1 * 4, true, false, false);
        if (second && w2 && h2)
            add_output(second, (int)w2, (int)h2, (int)w2 * 4, true, false,
                       false);
        return 0;
    }
    /* Intel iGPU: те же выходы, что у NVIDIA (lit + два кадра) */
    if (intel_disp_lit()) {
        uint32_t iw1 = 0, ih1 = 0, ip1 = 0, iw2 = 0, ih2 = 0, ip2 = 0;
        volatile uint8_t *ifirst = intel_first_fb(&iw1, &ih1, &ip1);
        volatile uint8_t *isecond = intel_second_fb(&iw2, &ih2, &ip2);
        if (ifirst && iw1 && ih1) {
            int intel_count;
            add_output(ifirst, (int)iw1, (int)ih1, (int)ip1, false,
                       intel_fb_swaprb(0), !intel_fb_swaprb(0));
            if (isecond && iw2 && ih2)
                add_output(isecond, (int)iw2, (int)ih2, (int)ip2, false,
                           intel_fb_swaprb(1), !intel_fb_swaprb(1));
            intel_count = g_out_count;
            if (nv_cold)
                append_nvidia_cold();
            kprintf(0, "[gfx] выходы Intel iGPU: %d (%ux%u %s%s)\r\n",
                    intel_count, iw1, ih1, intel_fb_swaprb(0) ? "BGRx" : "XRGB",
                    intel_count > 1 ? (intel_fb_swaprb(1) ? " + BGRx" : " + XRGB") : "");
            return 0;
        }
    }
    if (nv_cold) {
        /* Панель несёт GOP (кадр прошивки), внешний экран - холодная
           головка NVIDIA: панель первой, внешний вторым. */
        uint32_t cw = 0, ch = 0;
        if (nvidia_first_fb(&cw, &ch) && cw && ch) {
            add_bootfb_output(); /* может не быть - тогда только внешний */
            append_nvidia_cold();
            return 0;
        }
    }
    if (add_bootfb_output())
        return 0;
    return -1;
}

static int init_wm_for_outputs(int count)
{
    int w = 0, h = 0, i;
    for (i = 0; i < count; i++) {
        w += g_out[i].w;
        h = imax(h, g_out[i].h);
    }
    if (udwm_init(w, h, present_all, NULL) != 0)
        return -1;
    {
        ud_rect mons[UD_MAX_OUTPUTS];
        int mi;
        for (mi = 0; mi < count; mi++)
            mons[mi] = ud_rect_make(g_out[mi].xoff, 0, g_out[mi].w,
                                    g_out[mi].h);
        udwm_set_monitors(mons, count);
    }
    udwm_set_font(&g_font);
    udshell_set_font(&g_font);
    udshell_attach();
    inout_set_screen_bounds(w, h);
    return 0;
}

int udgfx_init_from_bootfb(void)
{
    load_font();
    if (probe_outputs() != 0)
        return -1;
    if (g_out_count == 2) {
        if (init_wm_for_outputs(2) == 0)
            return 0;
        kprintf(0, "[gfx] WM на два выхода не поднялся - второй экран отключён\r\n");
    }
    if (init_wm_for_outputs(1) == 0) {
        g_out_count = 1; /* объединённый буфер не влез - один экран */
        return 0;
    }
    return -1;
}

static void clear_outputs(void)
{
    int i;
    for (i = 0; i < g_out_count; i++) {
        const ud_output_t *o = &g_out[i];
        int y;
        for (y = 0; y < o->h; y++)
            memset((uint8_t *)o->mem + (size_t)y * (size_t)o->pitch, 0,
                   (size_t)o->pitch);
    }
}

void udgfx_clear_bootfb(void)
{
    clear_outputs();
}
