// Intel HD/UHD/Iris Graphics (iGPU): выходы для fbdriver той же формы,
// что у NVIDIA (lit + first/second fb), второй монитор поддержан.
//
// Что умеет v1 (Broadwell Gen8 и новее, регистры совпадают до Alder Lake):
//  - находит устройство (8086, класс 03:00), маппит MMIO (BAR0/GTTMMADR);
//  - берёт выходы из GOP-кадров прошивки (Limine отдаёт их массивом:
//    первый монитор - fb0, второй - fb1, если прошивка его завела);
//  - явно включает primary plane каждого выхода на свой кадр
//    (PLANE_CTL/SURF Gen9+), если прошивка оставила его выключенным:
//    формат и тайминги не трогаем - это то, что выставил GOP.
//  - кадр только XRGB8888 (как NVIDIA VRAM ожидает fbdriver fast-path).
//
// Чего нет (честно): собственного modeset (link training DP/eDP, PLL,
// GMBUS/EDID) - в отличие от NVIDIA-драйвера выходы Intel берутся готовыми
// от прошивки. Если GOP завёл один экран, второй не появится, пока
// прошивка его не включит (два монитора до загрузки). Полноценный KMS -
// отдельная задача; здесь важны регистрация устройства, владение
// скан-аутом и честные два выхода при двух GOP-кадрах.

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <memory.h>
#include <mm/vmm.h>
#include <drv/drvm.h>
#include <drv/intel.h>
#include <limine.h>
#include <stb.h>

extern struct limine_framebuffer *boot_framebuffer(void);
extern struct limine_framebuffer *boot_framebuffer_n(int n);

/* Gen9+ primary plane (1 = plane index 1): pipe*0x4000 */
#define PLANE_CTL(pipe)   (0x70180u + (uint64_t)(pipe) * 0x4000u)
#define PLANE_SURF(pipe)  (0x70184u + (uint64_t)(pipe) * 0x4000u)
#define PLANE_CTL_ENABLE  (1u << 31)

static volatile uint8_t *g_mmio;
static uint16_t g_devid;
static bool g_gen8plus;
static bool g_probed;
static struct limine_framebuffer *g_fb[2];
static int g_nfb;

static inline uint32_t mmio_read(uint64_t off) {
    return *(volatile uint32_t *)(g_mmio + off);
}
static inline void mmio_write(uint64_t off, uint32_t v) {
    *(volatile uint32_t *)(g_mmio + off) = v;
}

/* Поколение по device-id: Broadwell..Raptor Lake имеют одинаковую
   раскладку primary plane (0x70180 + pipe*0x4000). */
static bool devid_gen8plus(uint16_t id) {
    if (id >= 0x1600 && id <= 0x16FF) return true;   /* Broadwell */
    if (id >= 0x1900 && id <= 0x19FF) return true;   /* Skylake */
    if (id >= 0x5900 && id <= 0x59FF) return true;   /* Kaby/Coffee/Gemini */
    if (id >= 0x3E00 && id <= 0x3EFF) return true;   /* Coffee/Amber */
    if (id >= 0x9B00 && id <= 0x9BFF) return true;   /* Comet */
    if (id >= 0x8A00 && id <= 0x8AFF) return true;   /* Ice Lake */
    if (id >= 0x9A00 && id <= 0x9AFF) return true;   /* Tiger Lake */
    if (id >= 0x4600 && id <= 0x46FF) return true;   /* Alder Lake ( subset) */
    if (id >= 0xA700 && id <= 0xA7FF) return true;   /* Raptor Lake */
    return false;
}

static bool fb_is_xrgb8888(const struct limine_framebuffer *fb) {
    return fb && fb->address && fb->bpp == 32 &&
           fb->red_mask_size == 8 && fb->red_mask_shift == 16 &&
           fb->green_mask_size == 8 && fb->green_mask_shift == 8 &&
           fb->blue_mask_size == 8 && fb->blue_mask_shift == 0 &&
           fb->width > 0 && fb->height > 0 && fb->pitch >= fb->width * 4;
}

/* Включить primary plane на GOP-кадр, если прошивка его оставила
   выключенным (формат/тайминги/шаг не трогаем - они уже верные). */
static void ensure_plane(int pipe, const struct limine_framebuffer *fb) {
    if (!g_gen8plus || !g_mmio) return;
    uint32_t ctl = mmio_read(PLANE_CTL(pipe));
    uint32_t surf = mmio_read(PLANE_SURF(pipe));
    uint64_t want = (uint64_t)(uintptr_t)fb->address;
    if ((ctl & PLANE_CTL_ENABLE) && surf == (uint32_t)want) return;
    mmio_write(PLANE_SURF(pipe), (uint32_t)want);
    mmio_write(PLANE_CTL(pipe), ctl | PLANE_CTL_ENABLE);
    kprintf(0, "[intel] pipe %c: plane включён на GOP-кадр %ux%u\r\n",
            'A' + pipe, (unsigned)fb->width, (unsigned)fb->height);
}

static int intel_probe(device_t *dev) {
    if (dev->vendor_id != 0x8086) return -1;
    g_devid = dev->product_id;
    g_gen8plus = devid_gen8plus(g_devid);

    uint64_t bar = pci_bar_address(dev, 0);
    if (!bar) return -1;
    g_mmio = (volatile uint8_t *)vmm_map_mmio(bar, 0x100000,
        PTE_PRESENT | PTE_WRITABLE | PTE_NX | PTE_CACHE_DISABLE | PTE_WRITE_THROUGH);
    if (!g_mmio) return -1;

    g_nfb = 0;
    for (int i = 0; i < 2; ++i) {
        struct limine_framebuffer *fb = boot_framebuffer_n(i);
        if (!fb) break;
        if (!fb_is_xrgb8888(fb)) {
            kprintf(0, "[intel] GOP fb%d: формат не XRGB8888 - выход пропущен\r\n", i);
            continue;
        }
        g_fb[g_nfb++] = fb;
    }
    if (g_nfb == 0) {
        kprintf(0, "[intel] %04x: GOP-кадров XRGB8888 нет\r\n", g_devid);
        return -1;
    }
    for (int i = 0; i < g_nfb; ++i) ensure_plane(i, g_fb[i]);
    g_probed = true;
    kprintf(0, "[intel] %04x (%s): выходов %d (первый %ux%u)\r\n",
            g_devid, g_gen8plus ? "Gen8+" : "GOP-only", g_nfb,
            (unsigned)g_fb[0]->width, (unsigned)g_fb[0]->height);
    return 0;
}

static int intel_start(device_t *dev) {
    (void)dev;
    return g_probed ? 0 : -1;
}

static const struct driver_ops g_intel_ops = {
    .probe = intel_probe,
    .start = intel_start,
    .stop = NULL,
    .remove = NULL,
};

static driver_t g_intel_driver = {
    .name = "intel-i915-lite",
    .vendor_id = 0x8086,
    .product_id = 0,
    .class_code = 0x03,
    .subclass = 0x00,
    .prog_if = 0,
    .bus = BUS_PCI,
    .type = 0,
    .ops = &g_intel_ops,
};

void intel_driver_register(void) {
    register_driver(&g_intel_driver);
}

bool intel_disp_lit(void) {
    return g_probed && g_nfb > 0;
}

volatile uint8_t *intel_first_fb(uint32_t *w, uint32_t *h, uint32_t *pitch) {
    if (!intel_disp_lit()) return NULL;
    if (w) *w = (uint32_t)g_fb[0]->width;
    if (h) *h = (uint32_t)g_fb[0]->height;
    if (pitch) *pitch = (uint32_t)g_fb[0]->pitch;
    return (volatile uint8_t *)g_fb[0]->address;
}

volatile uint8_t *intel_second_fb(uint32_t *w, uint32_t *h, uint32_t *pitch) {
    if (!intel_disp_lit() || g_nfb < 2) return NULL;
    if (w) *w = (uint32_t)g_fb[1]->width;
    if (h) *h = (uint32_t)g_fb[1]->height;
    if (pitch) *pitch = (uint32_t)g_fb[1]->pitch;
    return (volatile uint8_t *)g_fb[1]->address;
}
