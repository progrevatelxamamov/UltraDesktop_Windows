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
//  - кадры XRGB8888 и BGRx8888 (BGRx - с обменом R/B в present fbdriver).
//
// Modeset (Gen8+): intel_drm_set_mode программирует тайминги транскодера
// (TRANS_HTOTAL/HSYNC/VTOTAL/VBLANK/VSYNC), включает PIPECONF и primary
// plane - то есть теперь именно мы включаем конвейер, а не прошивка
// (раньше ensure_plane честно писал "нужен modeset"). PLL и линк
// Тайминги транскодера, уже запрограммированные прошивкой под этот же
    //   размер кадра, set_mode не перетирает синтезом (PLL/линк прошивочные -
    //   самодельные тайминги разойдутся с ними по частоте): синтезированные
    //   тайминги пишутся, только если в TRANS_* нет правдоподобных значений.
    // (DP/eDP training, GMBUS/EDID) по-прежнему от прошивки: кадр скан-аута -
// GOP-буфер, поэтому режим обязан совпадать с ним по размеру, иначе
// set_mode отказывается. Если прошивка завела один экран, второй не
// появится, пока прошивка его не включит (два монитора до загрузки).

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <memory.h>
#include <mm/vmm.h>
#include <drv/drvm.h>
#include <drv/intel.h>
#include <limine.h>
#include <stb.h>
#include <drm/drm.h>
#include <mm/malloc.h>
#include <errno.h>

extern struct limine_framebuffer *boot_framebuffer(void);
extern struct limine_framebuffer *boot_framebuffer_n(int n);
extern int boot_framebuffer_count(void);

/* Gen9+ primary plane (1 = plane index 1): pipe*0x4000 */
#define PLANE_CTL(pipe)   (0x70180u + (uint64_t)(pipe) * 0x4000u)
#define PLANE_SURF(pipe)  (0x70184u + (uint64_t)(pipe) * 0x4000u)
#define PLANE_CTL_ENABLE  (1u << 31)
#define PLANE_STRIDE(pipe) (0x701b0u + (uint64_t)(pipe) * 0x4000u)
#define PIPECONF(pipe)     (0x70008u + (uint64_t)(pipe) * 0x1000u)
#define PIPECONF_ENABLE    (1u << 31)
/* Транскодер Gen8+: тайминги кадра (значения минус один).
   HBLANK (0x60004) сознательно не пишем: на части поколений по этому
   смещению живёт PIPE_SRC, а его значение от прошивки для GOP-кадра
   уже верно. */
#define TRANS_HTOTAL(pipe) (0x60000u + (uint64_t)(pipe) * 0x1000u)
#define TRANS_HSYNC(pipe)  (0x60008u + (uint64_t)(pipe) * 0x1000u)
#define TRANS_VTOTAL(pipe) (0x6000cu + (uint64_t)(pipe) * 0x1000u)
#define TRANS_VBLANK(pipe) (0x60010u + (uint64_t)(pipe) * 0x1000u)
#define TRANS_VSYNC(pipe)  (0x60014u + (uint64_t)(pipe) * 0x1000u)

static volatile uint8_t *g_mmio;
static uint16_t g_devid;
static bool g_gen8plus;
static bool g_probed;
static struct limine_framebuffer *g_fb[2];
static int g_nfb;
static struct drm_device *g_drm;
static bool g_fb_swaprb[2];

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

/* Принимаем 32bpp с масками 8/8/8 в любом порядке R/B: XRGB (r@16,b@0)
   напрямую, BGRx (r@0,b@16) - с обменом каналов в present (swaprb).
   GOP многих прошивок отдаёт именно BGRx; прежний строгий фильтр такие
   кадры отбрасывал целиком, и выходы Intel не поднимались вовсе. */
static bool fb_format_ok(const struct limine_framebuffer *fb, bool *swaprb)
{
    if (swaprb) *swaprb = false;
    if (!fb || !fb->address || fb->bpp != 32 ||
        fb->width == 0 || fb->height == 0 ||
        fb->green_mask_size != 8 || fb->green_mask_shift != 8 ||
        fb->red_mask_size != 8 || fb->blue_mask_size != 8 ||
        fb->pitch < fb->width * 4)
        return false;
    if (fb->red_mask_shift == 16 && fb->blue_mask_shift == 0)
        return true; /* XRGB8888 */
    if (fb->red_mask_shift == 0 && fb->blue_mask_shift == 16) {
        if (swaprb) *swaprb = true;
        return true; /* BGRx8888 */
    }
    return false;
}

/* Включить primary plane на GOP-кадр, если прошивка его оставила
   выключенным (формат/тайминги/шаг не трогаем - они уже верные). */
static void ensure_plane(int pipe, const struct limine_framebuffer *fb) {
    if (!g_gen8plus || !g_mmio) return;
    uint32_t ctl = mmio_read(PLANE_CTL(pipe));
    uint32_t surf = mmio_read(PLANE_SURF(pipe));
    uint32_t stride = mmio_read(PLANE_STRIDE(pipe));
    uint32_t pipeconf = mmio_read(PIPECONF(pipe));
    uint64_t want = (uint64_t)(uintptr_t)fb->address;
    kprintf(0, "[intel] pipe %c: PIPECONF=%08x PLANE_CTL=%08x SURF=%08x STRIDE=%u\r\n",
            'A' + pipe, pipeconf, ctl, surf, stride);
    if (!(pipeconf & PIPECONF_ENABLE))
        kprintf(0, "[intel] pipe %c: PIPECONF выключен прошивкой - plane один не зажжёт, включит modeset в start\r\n",
                'A' + pipe);
    if ((ctl & PLANE_CTL_ENABLE) && surf == (uint32_t)want) return;
    if (stride == 0)
        mmio_write(PLANE_STRIDE(pipe), (uint32_t)(fb->pitch / 64));
    mmio_write(PLANE_SURF(pipe), (uint32_t)want);
    mmio_write(PLANE_CTL(pipe), ctl | PLANE_CTL_ENABLE);
    kprintf(0, "[intel] pipe %c: plane включён на GOP-кадр %ux%u (PLANE_CTL=%08x)\r\n",
            'A' + pipe, (unsigned)fb->width, (unsigned)fb->height,
            mmio_read(PLANE_CTL(pipe)));
}

static int intel_probe(device_t *dev) {
    if (dev->vendor_id != 0x8086) return -1;
    if (g_probed && g_devid == dev->product_id)
        return 0; /* уже пробовались: не ремапить MMIO и не повторять логи */
    uint32_t cmd = pci_cfg_read32(dev->bus_num, dev->slot, dev->func, 0x04);
    pci_cfg_write32(dev->bus_num, dev->slot, dev->func, 0x04,
                    cmd | (1u << 1) | (1u << 2)); /* MEM + MASTER */
    g_devid = dev->product_id;
    g_gen8plus = devid_gen8plus(g_devid);

    uint64_t bar = pci_bar_address(dev, 0);
    if (!bar) return -1;
    g_mmio = (volatile uint8_t *)vmm_map_mmio(bar, 0x100000,
        PTE_PRESENT | PTE_WRITABLE | PTE_NX | PTE_CACHE_DISABLE | PTE_WRITE_THROUGH);
    if (!g_mmio) return -1;

    g_nfb = 0;
    int total = boot_framebuffer_count();
    kprintf(0, "[intel] GOP-кадров Limine всего: %d\r\n", total);
    for (int i = 0; i < total && g_nfb < 2; ++i) {
        struct limine_framebuffer *fb = boot_framebuffer_n(i);
        if (!fb) break;
        bool swaprb = false;
        if (!fb_format_ok(fb, &swaprb)) {
            kprintf(0, "[intel] GOP fb%d: %ux%u bpp%u r%u@%u g%u@%u b%u@%u pitch=%u - неподходящий формат, выход пропущен\r\n",
                    i, (unsigned)fb->width, (unsigned)fb->height, (unsigned)fb->bpp,
                    (unsigned)fb->red_mask_size, (unsigned)fb->red_mask_shift,
                    (unsigned)fb->green_mask_size, (unsigned)fb->green_mask_shift,
                    (unsigned)fb->blue_mask_size, (unsigned)fb->blue_mask_shift,
                    (unsigned)fb->pitch);
            continue;
        }
        bool dup = false;
        for (int j = 0; j < g_nfb; ++j)
            if (g_fb[j]->address == fb->address) dup = true;
        if (dup) {
            kprintf(0, "[intel] GOP fb%d: тот же кадр, что и предыдущий (клон прошивки) - пропуск\r\n", i);
            continue;
        }
        kprintf(0, "[intel] GOP fb%d: %ux%u %s pitch=%u\r\n",
                i, (unsigned)fb->width, (unsigned)fb->height,
                swaprb ? "BGRx" : "XRGB8888", (unsigned)fb->pitch);
        g_fb[g_nfb] = fb;
        g_fb_swaprb[g_nfb] = swaprb;
        ++g_nfb;
    }
    if (g_nfb == 0) {
        kprintf(0, "[intel] %04x: подходящих GOP-кадров нет\r\n", g_devid);
        return -1;
    }
    for (int i = 0; i < g_nfb; ++i) ensure_plane(i, g_fb[i]);
    g_probed = true;
    kprintf(0, "[intel] %04x (%s): выходов %d (первый %ux%u %s)\r\n",
            g_devid, g_gen8plus ? "Gen8+" : "GOP-only", g_nfb,
            (unsigned)g_fb[0]->width, (unsigned)g_fb[0]->height,
            g_fb_swaprb[0] ? "BGRx" : "XRGB8888");
    if (g_nfb < 2)
        kprintf(0, "[intel] прошивка отдала только один GOP-кадр: второй монитор без обучения линков (DP/eDP training) не зажжётся\r\n");
    return 0;
}

/* Дополнить режим правдоподобными таймингами, если DRM-слой их не дал
    * (наши же режимы ниже регистрируются с синтезированными таймингами). */
static void intel_synth_timing(const struct drm_mode_info *m,
                               struct drm_mode_info *out)
{
    *out = *m;
    uint32_t w = m->width ? m->width : m->hdisplay;
    uint32_t h = m->height ? m->height : m->vdisplay;
    if (!w || !h)
        return;
    if (!out->width) out->width = w;
    if (!out->height) out->height = h;
    if (!out->hdisplay) out->hdisplay = w;
    if (!out->vdisplay) out->vdisplay = h;
    if (out->htotal <= out->hdisplay) {
        out->hsync_start = out->hdisplay + 8;
        out->hsync_end = out->hdisplay + 8 + 32;
        out->htotal = out->hdisplay + 160;
    }
    if (out->vtotal <= out->vdisplay) {
        uint32_t vs = out->vdisplay;
        out->vsync_start = vs + 3;
        out->vsync_end = vs + 8;
        out->vtotal = vs + (vs >> 5) + 8;
    }
}

static int intel_drm_set_mode(struct drm_device *dev, int crtc,
                              const struct drm_mode_info *mode)
{
    (void)dev;
    if (!mode || !g_mmio || crtc < 0 || crtc >= g_nfb)
        return -ENODEV;
    if (!g_gen8plus) {
        kprintf(0, "[intel] modeset: поколение %04x не Gen8+, только GOP-путь\r\n",
                g_devid);
        return -ENODEV;
    }
    const struct limine_framebuffer *fb = g_fb[crtc];
    struct drm_mode_info m;
    intel_synth_timing(mode, &m);
    if (m.width != fb->width || m.height != fb->height) {
        kprintf(0, "[intel] modeset pipe %c: режим %ux%u не совпадает с GOP-кадром %ux%u - отказ (PLL/линк не перепрограммируются)\r\n",
                'A' + crtc, (unsigned)m.width, (unsigned)m.height,
                (unsigned)fb->width, (unsigned)fb->height);
        return -EINVAL;
    }
    uint32_t oldconf = mmio_read(PIPECONF(crtc));
    /* Если прошивка уже запрограммировала в TRANS_* тайминги под этот же
       размер кадра - не перетираем их синтезом: PLL/линк прошивочные, и
       самодельный htotal/vtotal разойдётся с ними по пиксельной частоте.
       Включаем только PIPECONF+plane (ниже). Синтез - только когда в
       регистрах нет правдоподобных значений (труба была мертва). */
    uint32_t cht = mmio_read(TRANS_HTOTAL(crtc));
    uint32_t chs = mmio_read(TRANS_HSYNC(crtc));
    uint32_t cvt = mmio_read(TRANS_VTOTAL(crtc));
    uint32_t cvb = mmio_read(TRANS_VBLANK(crtc));
    uint32_t cvs = mmio_read(TRANS_VSYNC(crtc));
    uint32_t cur_hdisplay = (cht & 0xFFFFu) + 1;
    uint32_t cur_htotal = (cht >> 16) + 1;
    uint32_t cur_hsync_start = (chs & 0xFFFFu) + 1;
    uint32_t cur_hsync_end = (chs >> 16) + 1;
    uint32_t cur_vdisplay = (cvt & 0xFFFFu) + 1;
    uint32_t cur_vtotal = (cvt >> 16) + 1;
    uint32_t cur_vblank_start = (cvb & 0xFFFFu) + 1;
    uint32_t cur_vblank_end = (cvb >> 16) + 1;
    uint32_t cur_vsync_start = (cvs & 0xFFFFu) + 1;
    uint32_t cur_vsync_end = (cvs >> 16) + 1;
    bool cur_ok = cur_hdisplay == m.width && cur_vdisplay == m.height &&
                  cur_htotal > m.width && cur_vtotal > m.height &&
                  cur_hsync_start >= m.width && cur_hsync_end >= cur_hsync_start &&
                  cur_hsync_end < cur_htotal &&
                  cur_vsync_start >= m.height && cur_vsync_end >= cur_vsync_start &&
                  cur_vsync_end < cur_vtotal &&
                  cur_vblank_start >= m.height && cur_vblank_end >= cur_vblank_start &&
                  cur_vblank_end <= cur_vtotal;
    if (cur_ok) {
        m.htotal = cur_htotal;
        m.vtotal = cur_vtotal;
        m.hsync_start = cur_hsync_start;
        m.hsync_end = cur_hsync_end;
        m.vsync_start = cur_vsync_start;
        m.vsync_end = cur_vsync_end;
        kprintf(0, "[intel] modeset pipe %c: тайминги прошивки сохранены (ht=%u vt=%u)\r\n",
                'A' + crtc, m.htotal, m.vtotal);
    } else {
        mmio_write(TRANS_HTOTAL(crtc), ((m.htotal - 1) << 16) | (m.hdisplay - 1));
        mmio_write(TRANS_HSYNC(crtc), ((m.hsync_end - 1) << 16) | (m.hsync_start - 1));
        mmio_write(TRANS_VTOTAL(crtc), ((m.vtotal - 1) << 16) | (m.vdisplay - 1));
        mmio_write(TRANS_VBLANK(crtc), ((m.vtotal - 1) << 16) | (m.vsync_start - 1));
        mmio_write(TRANS_VSYNC(crtc), ((m.vsync_end - 1) << 16) | (m.vsync_start - 1));
    }
    mmio_write(PIPECONF(crtc), oldconf | PIPECONF_ENABLE);
    mmio_write(PLANE_STRIDE(crtc), (uint32_t)(fb->pitch / 64));
    mmio_write(PLANE_SURF(crtc), (uint32_t)(uintptr_t)fb->address);
    uint32_t ctl = mmio_read(PLANE_CTL(crtc));
    mmio_write(PLANE_CTL(crtc), ctl | PLANE_CTL_ENABLE);
    kprintf(0, "[intel] modeset pipe %c: %ux%u ht=%u vt=%u PIPECONF=%08x (был %08x)\r\n",
            'A' + crtc, (unsigned)m.width, (unsigned)m.height,
            (unsigned)m.htotal, (unsigned)m.vtotal,
            mmio_read(PIPECONF(crtc)), oldconf);
    return 0;
}

static const struct drm_driver_ops g_intel_drm_ops = {
    .set_mode = intel_drm_set_mode,
    .cleanup = NULL,
};

static int intel_start(device_t *dev) {
    (void)dev;
    if (!g_probed)
        return -1;
    if (g_drm)
        return 0; /* повторный start: DRM-устройство уже зарегистрировано */
    struct drm_device *drm = drm_register_device("intel", &g_intel_drm_ops);
    g_drm = drm;
    if (drm) {
        for (int i = 0; i < g_nfb; i++) {
            const struct limine_framebuffer *fb = g_fb[i];
            int crtc = drm_add_crtc(drm);
            struct drm_fb *dfb = calloc(1, sizeof(*dfb));
            if (dfb) {
                dfb->id = drm->next_fb_id++;
                dfb->width = (uint32_t)fb->width;
                dfb->height = (uint32_t)fb->height;
                dfb->pitch = (uint32_t)fb->pitch;
                dfb->bpp = fb->bpp;
                dfb->phys = (uint64_t)(uintptr_t)fb->address;
                dfb->virt = fb->address;
                dfb->size = (uint64_t)fb->pitch * fb->height;
                dfb->is_primary = (i == 0);
                dfb->device_backed = true;
                dfb->next = drm->fbs;
                drm->fbs = dfb;
            }
            struct drm_mode_info mode;
            memset(&mode, 0, sizeof(mode));
            mode.width = (uint32_t)fb->width;
            mode.height = (uint32_t)fb->height;
            mode.hdisplay = mode.width;
            mode.vdisplay = mode.height;
            intel_synth_timing(&mode, &mode);
            char cname[16];
            stbsp_snprintf(cname, sizeof(cname), "IGD%d", i);
            int conn = drm_add_connector(drm, cname, true);
            if (conn >= 0) {
                drm->connectors[conn].crtc_mask =
                    crtc >= 0 ? (1u << crtc) : 1u;
                drm_add_mode(drm, conn, &mode);
            }
            if (crtc >= 0 && dfb) {
                drm_set_crtc(drm, crtc, dfb->id);
                /* drm_set_crtc только записывает состояние в DRM - аппаратный
                   modeset (тайминги транскодера, PIPECONF, plane) делает
                   ops->set_mode, и без этого вызова прошивочно-выключенная
                   труба оставалась выключенной ("нужен modeset" в ensure_plane). */
                int src = intel_drm_set_mode(drm, crtc, &mode);
                if (src != 0)
                    kprintf(0, "[intel] modeset pipe %c не применился: %d (остаётся GOP-состояние прошивки)\r\n",
                            'A' + i, src);
            }
        }
        kprintf(0, "[intel] DRM: устройство %d, выходов %d (modeset Gen8+)\r\n",
                drm->index, g_nfb);
    }
    return 0;
}

static void intel_remove(device_t *dev) {
    (void)dev;
    if (g_drm) {
        drm_unregister_device(g_drm);
        g_drm = NULL;
    }
    g_mmio = NULL; /* HHDM-мэппинг не снимаем: он общий для диапазона */
    g_nfb = 0;
    g_probed = false;
    g_devid = 0;
    g_gen8plus = false;
}

static const struct driver_ops g_intel_ops = {
    .probe = intel_probe,
    .start = intel_start,
    .stop = NULL,
    .remove = intel_remove,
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

bool intel_fb_swaprb(int idx) {
    if (idx < 0 || idx > 1 || idx >= g_nfb) return false;
    return g_fb_swaprb[idx];
}
