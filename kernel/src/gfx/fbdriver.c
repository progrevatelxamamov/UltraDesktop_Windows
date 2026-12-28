/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - вывод заднего буфера менеджера в кадр прошивки Limine.
 * Как present в framebuffer.cpp ЫвакОС, только путь один: строки заднего
 * буфера в fb по маскам каналов; быстрый путь для обычного BGRA8888.
 * CE-копировщик сюда подключается позже тем же CardBlit-хуком.
 */
#include <gfx/wm.h>
#include <limine.h>
#include <string.h>
#include <services/inoutservice.h>

extern struct limine_framebuffer *boot_framebuffer(void);

static struct limine_framebuffer *g_fb;
static uint32_t g_rmask, g_gmask, g_bmask;
static int g_rmax, g_gmax, g_bmax;
static bool g_fast_bgra;

static uint32_t fb_channel(uint32_t value8, int mask_size, int mask_shift)
{
    uint32_t max = mask_size >= 32 ? 0xFFFFFFFFu : ((1u << mask_size) - 1u);
    return ((value8 * max / 255u) << mask_shift);
}

static void present_rows(void *ctx, const ud_surface *back, ud_rect rect)
{
    uint8_t *base;
    int y;
    (void)ctx;
    if (!g_fb || !g_fb->address)
        return;
    base = (uint8_t *)g_fb->address;
    for (y = rect.y; y < rect.y + rect.h; y++) {
        uint8_t *dst_row = base + (size_t)y * (size_t)g_fb->pitch;
        const uint32_t *src_row = back->px + (size_t)y * (size_t)back->stride;
        int x;
        if (g_fast_bgra) {
            uint32_t *dst = (uint32_t *)(dst_row + (size_t)rect.x * 4u);
            const uint32_t *src = src_row + rect.x;
            for (x = 0; x < rect.w; x++)
                dst[x] = src[x] | 0xFF000000u;
        } else {
            uint32_t *dst = (uint32_t *)(dst_row + (size_t)rect.x * 4u);
            const uint32_t *src = src_row + rect.x;
            for (x = 0; x < rect.w; x++) {
                uint32_t p = src[x];
                dst[x] = fb_channel((p >> 16) & 0xFFu, g_fb->red_mask_size, g_fb->red_mask_shift)
                       | fb_channel((p >> 8) & 0xFFu, g_fb->green_mask_size, g_fb->green_mask_shift)
                       | fb_channel(p & 0xFFu, g_fb->blue_mask_size, g_fb->blue_mask_shift);
            }
        }
    }
    (void)g_rmask; (void)g_gmask; (void)g_bmask;
    (void)g_rmax; (void)g_gmax; (void)g_bmax;
}

int udgfx_init_from_bootfb(void)
{
    struct limine_framebuffer *fb = boot_framebuffer();
    if (!fb || !fb->address || fb->bpp != 32)
        return -1;
    g_fb = fb;
    g_fast_bgra = fb->red_mask_size == 8 && fb->red_mask_shift == 16 &&
                  fb->green_mask_size == 8 && fb->green_mask_shift == 8 &&
                  fb->blue_mask_size == 8 && fb->blue_mask_shift == 0;
    if (udwm_init((int)fb->width, (int)fb->height, present_rows, NULL) != 0)
        return -1;
    inout_set_screen_bounds((int32_t)fb->width, (int32_t)fb->height);
    return 0;
}

void udgfx_clear_bootfb(void)
{
    uint64_t y;
    if (!g_fb || !g_fb->address)
        return;
    for (y = 0; y < g_fb->height; y++)
        memset((uint8_t *)g_fb->address + (size_t)y * (size_t)g_fb->pitch, 0, g_fb->pitch);
}
