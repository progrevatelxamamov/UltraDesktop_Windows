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
#include <mm/pmm.h>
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
static int g_ver;                 /* 8=BDW 9/10=SKL..CML 11=ICL 12+=TGL+ */
static uint64_t g_fb_phys[2];     /* физический адрес кадра выхода (для SURF) */
static struct limine_framebuffer g_own_fb; /* наш кадр второго выхода (шаг 2) */
static bool g_second_own;
static size_t g_own_pages;
static struct drm_mode_info g_cold_mode;
static bool g_cold_mode_valid;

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

/* Display version по device-id (для раскладки регистров шага 2) */
static int devid_ver(uint16_t id) {
    if (id >= 0x1600 && id <= 0x16FF) return 8;   /* Broadwell */
    if (id >= 0x8A00 && id <= 0x8AFF) return 11;  /* Ice Lake */
    if (id >= 0x9A00 && id <= 0x9AFF) return 12;  /* Tiger Lake */
    if (id >= 0x4600 && id <= 0x46FF) return 12;  /* Alder Lake */
    if (id >= 0xA700 && id <= 0xA7FF) return 12;  /* Raptor Lake */
    return 9;                                     /* Skylake..Comet */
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
    uint64_t want = g_fb_phys[pipe]; /* GOP: phys==address; свой кадр: настоящий phys */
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

/* =====================================================================
   Шаг 2: второй выход без GOP-кадра прошивки.
   Если Limine отдал только один кадр, сами поднимаем второй DP-выход:
   power wells -> AUX (DPCD) -> EDID по I2C-over-AUX -> чтение частоты
   PLL прошивки (перепрограммировать чужой DPLL нельзя - он может питать
   активный первый выход) -> DP link training -> свой кадр в RAM
   (pmm_alloc) -> обычный modeset в intel_start, как у GOP-выходов.
   HDMI без AUX не обучаем (нужен свой TMDS-PLL): только пробуем EDID
   битбэнгом GPIO ради диагностики в логе.
   ===================================================================== */

static void spin_iters(uint32_t n) {
    volatile uint32_t snk = 0;
    for (uint32_t i = 0; i < n; i++)
        snk ^= mmio_read(0x64010u); /* DP_AUX_CH_CTL_A: безвредное чтение */
    (void)snk;
}

static void ms_spin(uint32_t ms) { spin_iters(ms * 3000u); }

static bool pw_on(uint32_t reg, int idx, const char *what) {
    uint32_t req = 2u << (2 * idx);
    uint32_t state = 1u << (2 * idx);
    mmio_write(reg, mmio_read(reg) | req);
    for (int i = 0; i < 200000; i++)
        if (mmio_read(reg) & state)
            return true;
    kprintf(0, "[intel] power well %s (reg %05x idx %d): STATE не поднялся, val=%08x\r\n",
            what, reg, idx, mmio_read(reg));
    return false;
}

static void wells_on(int port) {
    if (g_ver >= 11) {
        pw_on(0x45450u, port, "ddi-io"); /* ICL_PWR_WELL_CTL_DDI1: DDI_A=0.. */
        pw_on(0x45440u, port, "aux-io"); /* ICL_PWR_WELL_CTL_AUX1: AUX_A=0.. */
    } else {
        pw_on(0x45400u, port == 0 ? 1 : port + 1, "ddi-io"); /* SKL CTL1: B=2, C=3 */
        pw_on(0x45400u, 15, "pw2");                          /* SKL PW_2: AUX B/C */
    }
}

/* --- DP AUX: пакеты до 20 байт, в регистрах данных байты big-endian --- */
static uint32_t aux_pack_bytes(const uint8_t *b, int n) {
    uint32_t v = 0;
    if (n > 4) n = 4;
    for (int i = 0; i < n; i++)
        v |= (uint32_t)b[i] << ((3 - i) * 8);
    return v;
}

static void aux_unpack_bytes(uint32_t w, uint8_t *b, int n) {
    if (n > 4) n = 4;
    for (int i = 0; i < n; i++)
        b[i] = (uint8_t)(w >> ((3 - i) * 8));
}

/* >=1: байт ответа получено (включая статус-байт), -1: таймаут/ошибка */
static int aux_xfer(int port, const uint8_t *send, int send_len, uint8_t *recv, int recv_cap) {
    uint32_t ctl = 0x64010u + (uint32_t)port * 0x100u;
    uint32_t data = 0x64014u + (uint32_t)port * 0x100u;
    uint32_t st = mmio_read(ctl);
    int guard = 0;
    while ((st & (1u << 31)) && guard++ < 100000)
        st = mmio_read(ctl);
    if (st & (1u << 31))
        return -1; /* движок занят чужим обменом - не трогаем */
    for (int i = 0; i < 5; i++)
        mmio_write(data + (uint32_t)i * 4u, aux_pack_bytes(send + i * 4, send_len - i * 4));
    uint32_t v;
    if (g_ver >= 9) {
        /* SKL+: FW_SYNC_LEN=18, SYNC_LEN=32 (в поля пишется len-1) */
        v = (1u << 31) | (1u << 30) | (1u << 29) | (1u << 28) | (3u << 26) |
            (1u << 25) | ((uint32_t)send_len << 20) | (17u << 5) | 31u;
    } else {
        /* pre-SKL (BDW): BIT_CLOCK_2X=rawclk/2 (порты B/C), PRECHARGE_2US=3 */
        v = (1u << 31) | (1u << 30) | (1u << 29) | (1u << 28) | (1u << 26) |
            (1u << 25) | ((uint32_t)send_len << 20) | (3u << 16) | (24000u / 2u);
    }
    mmio_write(ctl, v);
    guard = 0;
    st = mmio_read(ctl);
    while ((st & (1u << 31)) && guard++ < 300000)
        st = mmio_read(ctl);
    if (st & (1u << 31))
        return -1; /* завис: поля при SEND_BUSY менять нельзя */
    mmio_write(ctl, st | (1u << 30) | (1u << 29) | (1u << 28) | (1u << 25));
    if (st & ((1u << 28) | (1u << 25)))
        return -1; /* timeout / receive error */
    int n = (int)((st >> 20) & 0x1F);
    if (n > 20 || n > recv_cap)
        return -1;
    for (int i = 0; i < 5; i++)
        aux_unpack_bytes(mmio_read(data + (uint32_t)i * 4u), recv + i * 4, n - i * 4);
    return n;
}

/* Один нативный DPCD-запрос. >=0: байт данных (или ACK при записи),
   -1: NACK/ошибка, -2: DEFER */
static int dpcd_once(int port, bool wr, uint32_t addr, uint8_t *buf, int len) {
    uint8_t msg[20];
    uint8_t resp[20];
    int chunk = len > 16 ? 16 : len;
    msg[0] = (uint8_t)(((wr ? 0x8u : 0x9u) << 4) | ((addr >> 16) & 0xF));
    msg[1] = (uint8_t)(addr >> 8);
    msg[2] = (uint8_t)addr;
    msg[3] = (uint8_t)(chunk - 1);
    int mlen = 4;
    if (wr) {
        memcpy(msg + 4, buf, chunk);
        mlen = 4 + chunk;
    }
    int n = aux_xfer(port, msg, mlen, resp, sizeof(resp));
    if (n < 1)
        return -1;
    int rep = resp[0] & 3;
    if (rep == 1)
        return -1;
    if (rep == 2)
        return -2;
    if (!wr) {
        if (n - 1 < chunk)
            return -1;
        memcpy(buf, resp + 1, chunk);
    }
    return chunk;
}

static int dpcd_read_full(int port, uint32_t addr, uint8_t *buf, int len) {
    int done = 0;
    while (done < len) {
        int r = -1;
        for (int t = 0; t < 8 && r < 0; t++) {
            r = dpcd_once(port, false, addr + (uint32_t)done, buf + done, len - done);
            if (r == -2)
                ms_spin(1);
        }
        if (r < 0)
            return -1;
        done += r;
    }
    return 0;
}

static int dpcd_write_full(int port, uint32_t addr, const uint8_t *buf, int len) {
    int done = 0;
    while (done < len) {
        int r = -1;
        for (int t = 0; t < 8 && r < 0; t++) {
            r = dpcd_once(port, true, addr + (uint32_t)done,
                          (uint8_t *)(void *)(buf + done), len - done);
            if (r == -2)
                ms_spin(1);
        }
        if (r < 0)
            return -1;
        done += r;
    }
    return 0;
}

/* --- I2C-over-AUX (EDID синка) --- */
/* 0=ACK, 1=NACK, 2=DEFER, -1=ошибка транспорта */
static int aux_i2c_once(int port, bool is_read, bool mot,
                        const uint8_t *tx, int txlen, uint8_t *rx, int rxlen) {
    uint8_t msg[20];
    uint8_t resp[20];
    uint8_t req = (is_read ? 1u : 0u) | (mot ? 4u : 0u);
    msg[0] = (uint8_t)(req << 4); /* адрес 0x50: старшие биты адреса = 0 */
    msg[1] = 0;
    msg[2] = 0x50;
    int mlen;
    if (is_read) {
        msg[3] = (uint8_t)(rxlen - 1);
        mlen = 4;
    } else {
        msg[3] = (uint8_t)(txlen - 1);
        memcpy(msg + 4, tx, txlen);
        mlen = 4 + txlen;
    }
    int n = aux_xfer(port, msg, mlen, resp, sizeof(resp));
    if (n < 1)
        return -1;
    int rep = (resp[0] >> 2) & 3;
    if (rep == 1)
        return 1;
    if (rep == 2)
        return 2;
    if (is_read) {
        if (n - 1 < rxlen)
            return -1;
        memcpy(rx, resp + 1, rxlen);
    }
    return 0;
}

static bool aux_i2c_write_off(int port, uint8_t off) {
    for (int t = 0; t < 10; t++) {
        int r = aux_i2c_once(port, false, true, &off, 1, NULL, 0);
        if (r == 0)
            return true;
        if (r == 1)
            return false;
        ms_spin(1);
    }
    return false;
}

static bool aux_i2c_read16(int port, uint8_t *rx) {
    for (int t = 0; t < 10; t++) {
        int r = aux_i2c_once(port, true, false, NULL, 0, rx, 16);
        if (r == 0)
            return true;
        if (r == 1)
            return false;
        ms_spin(2);
    }
    return false;
}

static bool edid_read_aux(int port, uint8_t *edid, int cap, int *nblocks_out) {
    static const uint8_t magic[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    *nblocks_out = 0;
    for (int blk = 0; blk < 2; blk++) {
        int base = blk * 128;
        if (base + 128 > cap)
            break;
        for (int off = 0; off < 128; off += 16) {
            if (!aux_i2c_write_off(port, (uint8_t)(base + off)))
                return false;
            if (!aux_i2c_read16(port, edid + base + off))
                return false;
            if (blk == 0 && off == 0 && memcmp(edid, magic, 8) != 0)
                return false;
        }
        *nblocks_out = blk + 1;
        if (blk == 0) {
            uint8_t sum = 0;
            for (int i = 0; i < 128; i++)
                sum = (uint8_t)(sum + edid[i]);
            if (sum != 0)
                return false;
            if (edid[126] == 0)
                break;
        }
    }
    return *nblocks_out >= 1;
}

struct cold_mode {
    struct drm_mode_info m;
    uint32_t pc_khz;
};

static int edid_modes(const uint8_t *edid, int nblocks, struct cold_mode *out, int maxout) {
    int count = 0;
    for (int blk = 0; blk < nblocks; blk++) {
        const uint8_t *b = edid + blk * 128;
        for (int d = 0; d < 4; d++) {
            const uint8_t *t = b + 54 + d * 18;
            uint32_t pc = ((uint32_t)t[0] | ((uint32_t)t[1] << 8)) * 10u;
            if (pc == 0)
                continue; /* не тайминг (имя/диапазон монитора) */
            uint32_t ha = (uint32_t)t[2] | (((uint32_t)t[4] & 0xF0u) << 4);
            uint32_t hb = (uint32_t)t[3] | (((uint32_t)t[4] & 0x0Fu) << 8);
            uint32_t va = (uint32_t)t[5] | (((uint32_t)t[7] & 0xF0u) << 4);
            uint32_t vb = (uint32_t)t[6] | (((uint32_t)t[7] & 0x0Fu) << 8);
            uint32_t hso = (uint32_t)t[8] | ((((uint32_t)t[11] >> 6) & 3u) << 8);
            uint32_t hsw = (uint32_t)t[9] | ((((uint32_t)t[11] >> 4) & 3u) << 8);
            uint32_t vso = ((uint32_t)t[10] >> 4) | ((((uint32_t)t[11] >> 2) & 3u) << 4);
            uint32_t vsw = ((uint32_t)t[10] & 0xFu) | (((uint32_t)t[11] & 3u) << 4);
            if (!ha || !va || count >= maxout)
                continue;
            struct drm_mode_info *m = &out[count].m;
            memset(m, 0, sizeof(*m));
            m->width = ha;
            m->height = va;
            m->hdisplay = ha;
            m->vdisplay = va;
            m->htotal = ha + hb;
            m->hsync_start = ha + hso;
            m->hsync_end = ha + hso + hsw;
            m->vtotal = va + vb;
            m->vsync_start = va + vso;
            m->vsync_end = va + vso + vsw;
            out[count].pc_khz = pc;
            count++;
        }
    }
    return count;
}

/* --- Чтение частоты PLL прошивки (Мбит/с линка DP); 0 = не узнать --- */
static uint32_t skl_cfgcr_mbps(int id) { /* SKL DPLL1..3: cfgcr по 8 байт */
    uint32_t c1 = mmio_read(0x6C040u + 8u * (uint32_t)(id - 1));
    uint32_t c2 = mmio_read(0x6C044u + 8u * (uint32_t)(id - 1));
    uint32_t p0v = (c2 >> 2) & 7u;
    uint32_t p0 = (p0v == 0) ? 1 : (p0v == 1) ? 2 : (p0v == 2) ? 3 : 7;
    uint32_t p2v = (c2 >> 5) & 3u;
    uint32_t p2 = (p2v == 0) ? 5 : (p2v == 1) ? 2 : (p2v == 2) ? 3 : 1;
    uint32_t p1 = (c2 & (1u << 7)) ? ((c2 >> 8) & 0xFFu) : 1;
    if (!p0 || !p1 || !p2)
        return 0;
    uint32_t dco = (c1 & 0x1FFu) * 24000u + (((c1 >> 9) & 0x7FFFu) * 24000u) / 0x8000u;
    return dco / (5u * p0 * p1 * p2) / 1000u;
}

static uint32_t combo_cfgcr_mbps(uint32_t cfg0_addr) { /* ICL/TGL combo PLL */
    uint32_t c0 = mmio_read(cfg0_addr);
    uint32_t c1 = mmio_read(cfg0_addr + 4);
    uint32_t p0v = (c1 >> 2) & 0xFu;
    uint32_t p0 = (p0v == 1) ? 2 : (p0v == 2) ? 3 : (p0v == 4) ? 5 : (p0v == 8) ? 7 : 0;
    uint32_t p2 = (c1 >> 6) & 7u;
    uint32_t p1 = (c1 & (1u << 9)) ? ((c1 >> 10) & 0xFFu) : 1;
    if (!p0 || !p1 || !p2)
        return 0;
    uint32_t dco = (c0 & 0x3FFu) * 24000u + (((c0 >> 10) & 0x7FFFu) * 24000u) / 0x8000u;
    return dco / (5u * p0 * p1 * p2) / 1000u;
}

static uint32_t wrpll_bdw_mbps(int pll) { /* BDW WRPLL_CTL1/2 */
    uint32_t v = mmio_read(pll == 1 ? 0x46040u : 0x46060u);
    uint32_t refsel = (v >> 28) & 3u;
    uint32_t refclk = (refsel == 3) ? 2700000u : 24000u; /* LCPLL иначе ~24МГц */
    uint32_t r = v & 0xFFu;
    uint32_t pd = (v >> 8) & 0x3Fu;
    uint32_t nn = (v >> 16) & 0xFFu;
    if (!r || !pd)
        return 0;
    return (refclk * nn / 10u) / (pd * r) * 2u / 1000u;
}

static uint32_t spll_mbps_read(void) {
    uint32_t f = (mmio_read(0x46020u) >> 26) & 3u;
    return f == 0 ? 1620 : f == 1 ? 2700 : f == 2 ? 5400 : 0;
}

static uint32_t mg_mbps(int tc) { /* ICL MG PLL: tc 0=TC1, 1=TC2 */
    uint32_t d0 = mmio_read(tc == 0 ? 0x168A00u : 0x169A00u);
    uint32_t d1 = mmio_read(tc == 0 ? 0x168A04u : 0x169A04u);
    uint32_t hs = mmio_read(tc == 0 ? 0x1688D4u : 0x1698D4u);
    uint32_t m1 = d1 & 0xFu;
    uint32_t m2i = d0 & 0xFFu;
    uint32_t m2f = (d0 & (1u << 30)) ? ((d0 >> 8) & 0x3FFFFFu) : 0;
    uint32_t hd = (hs >> 12) & 3u;
    uint32_t div1 = hd == 0 ? 2 : hd == 1 ? 3 : hd == 2 ? 5 : 7;
    uint32_t div2 = (hs >> 8) & 0xFu;
    if (!div2)
        div2 = 1;
    if (!m1)
        return 0;
    uint64_t tmp = (uint64_t)m1 * m2i * 24000ull +
                   (((uint64_t)m1 * m2f * 24000ull) >> 22);
    tmp /= (5ull * div1 * div2);
    return (uint32_t)(tmp / 1000u);
}

static uint32_t pll_link_mbps(int port) {
    uint32_t selreg = mmio_read(0x46100u + (uint32_t)port * 4u);
    if (g_ver <= 10) {
        uint32_t sel = (selreg >> 29) & 7u;
        switch (sel) {
        case 0: return 5400; /* LCPLL_2700 */
        case 1: return 2700; /* LCPLL_1350 */
        case 2: return 1620; /* LCPLL_810 */
        case 3: return spll_mbps_read();
        case 4: return g_ver == 8 ? wrpll_bdw_mbps(1) : skl_cfgcr_mbps(1);
        case 5: return g_ver == 8 ? wrpll_bdw_mbps(2) : skl_cfgcr_mbps(2);
        default: return 0;
        }
    }
    if (g_ver == 11) {
        /* комбо-порты ICL питаются от MG PLL; берём залоченный */
        int tc0 = port > 0 ? 1 : 0;
        for (int tc = tc0; tc >= 0; tc--) {
            uint32_t en = mmio_read(tc == 0 ? 0x46030u : 0x46034u);
            if (en & (1u << 30)) {
                uint32_t f = mg_mbps(tc);
                if (f)
                    return f;
            }
        }
        return mg_mbps(tc0);
    }
    /* TGL+: DDI_CLK_SEL в том же регистре (поле b31:28), PLL - combo DPLL0/1 */
    {
        uint32_t clksel = (selreg >> 28) & 0xFu;
        uint32_t f0 = combo_cfgcr_mbps(0x164284u);
        uint32_t f1 = combo_cfgcr_mbps(0x16428Cu);
        kprintf(0, "[intel] TGL+ порт %c: DDI_CLK_SEL=%u combo0=%u combo1=%u Mbps\r\n",
                'A' + port, clksel, f0, f1);
        if (clksel == 1)
            return f0;
        if (clksel == 2)
            return f1;
        if (clksel == 0) { /* вдруг селект живёт в DPCLKA_CFGCR0 */
            uint32_t dpc = mmio_read(0x164280u);
            uint32_t s2 = (dpc >> ((uint32_t)(port & 3) * 2u)) & 3u;
            if (s2 == 0)
                return f0;
            if (s2 == 1)
                return f1;
        }
        return 0; /* MG/DKL-путь не реализован */
    }
}

/* SPLL - единственный PLL, который можно тронуть не задев чужой выход
   (и только если другой порт на нём не сидит, см. проверку ниже). */
static uint32_t try_spll(int port, uint32_t sink_mbps) {
    if (g_ver > 10)
        return 0;
    uint32_t mbps, ffield;
    if (sink_mbps >= 2700) {
        mbps = 2700;
        ffield = 1;
    } else if (sink_mbps >= 1620) {
        mbps = 1620;
        ffield = 0;
    } else {
        return 0;
    }
    for (int p = 0; p < 3; p++) {
        if (p == port)
            continue;
        uint32_t s = (mmio_read(0x46100u + (uint32_t)p * 4u) >> 29) & 7u;
        if (s == 3) {
            kprintf(0, "[intel] SPLL занят портом %c - перепрограммировать нельзя\r\n", 'A' + p);
            return 0;
        }
    }
    mmio_write(0x46020u, (1u << 31) | (3u << 28) | (ffield << 26)); /* EN|REF_LCPLL|FREQ */
    uint32_t v = mmio_read(0x46100u + (uint32_t)port * 4u);
    v = (v & ~(7u << 29)) | (3u << 29);
    mmio_write(0x46100u + (uint32_t)port * 4u, v);
    ms_spin(3);
    uint32_t got = pll_link_mbps(port);
    kprintf(0, "[intel] SPLL порт %c: задано %u, читается %u Mbps\r\n", 'A' + port, mbps, got);
    return got == mbps ? mbps : 0;
}

static bool sink_supports(uint32_t sink_max_mbps, uint32_t mbps) {
    return (mbps == 1620 && sink_max_mbps >= 1620) ||
           (mbps == 2700 && sink_max_mbps >= 2700) ||
           (mbps == 5400 && sink_max_mbps >= 5400) ||
           (mbps == 8100 && sink_max_mbps >= 8100);
}

static uint8_t rate_code_dpcd(uint32_t mbps) {
    return mbps >= 8100 ? 0x1E : mbps >= 5400 ? 0x14 : mbps >= 2700 ? 0x0A : 0x06;
}

static uint32_t phy_rate_field(uint32_t mbps) { /* DDI_BUF_CTL b23:20 */
    return mbps >= 8100 ? 3 : mbps >= 5400 ? 2 : mbps >= 2700 ? 1 : 0;
}

/* need: 0x1=CR_DONE, 0x7=EQ_DONE+SYMBOL_LOCKED по всем линиям */
static bool lanes_ok(int port, int lanes, uint8_t need) {
    uint8_t s0 = 0, s1 = 0;
    if (dpcd_read_full(port, 0x202, &s0, 1) != 0)
        return false;
    if (lanes > 2 && dpcd_read_full(port, 0x203, &s1, 1) != 0)
        return false;
    for (int l = 0; l < lanes; l++) {
        uint8_t v = (l < 2) ? s0 : s1;
        uint8_t nib = (uint8_t)((v >> ((l & 1) * 4)) & 7u);
        if ((nib & need) != need)
            return false;
    }
    return true;
}

static void apply_adjust(int port, int lanes, uint8_t lvl[4]) {
    uint8_t adj[2] = {0, 0};
    dpcd_read_full(port, 0x206, adj, 1);
    if (lanes > 2)
        dpcd_read_full(port, 0x207, adj + 1, 1);
    for (int l = 0; l < lanes; l++) {
        uint8_t a = adj[l >> 1];
        int sh = (l & 1) * 4;
        uint8_t swing = (uint8_t)((a >> sh) & 3u);
        uint8_t pre = (uint8_t)((a >> (sh + 2)) & 3u);
        if (swing)
            lvl[l] = (uint8_t)((lvl[l] & ~3u) | swing);
        if (pre)
            lvl[l] = (uint8_t)((lvl[l] & ~(3u << 3)) | (uint8_t)(pre << 3));
    }
    for (int l = 0; l < lanes; l++)
        dpcd_write_full(port, 0x103u + (uint32_t)l, &lvl[l], 1);
}

static bool dp_link_train(int port, uint32_t mbps, int lanes) {
    uint8_t b;
    b = 1;
    dpcd_write_full(port, 0x600, &b, 1); /* SET_POWER D0 */
    b = rate_code_dpcd(mbps);
    dpcd_write_full(port, 0x100, &b, 1); /* LINK_BW_SET */
    b = (uint8_t)(lanes | 0x80);         /* + enhanced framing */
    dpcd_write_full(port, 0x101, &b, 1); /* LANE_COUNT_SET */
    b = 0;
    dpcd_write_full(port, 0x107, &b, 1); /* без SSC (внешний DP) */
    uint8_t lvl[4] = {0, 0, 0, 0};
    for (int l = 0; l < lanes; l++) {
        uint8_t z = 0;
        dpcd_write_full(port, 0x103u + (uint32_t)l, &z, 1);
    }
    b = 1;
    dpcd_write_full(port, 0x102, &b, 1); /* TRAINING_PATTERN_1 (clock recovery) */
    ms_spin(2);
    bool cr = false;
    for (int t = 0; t < 6; t++) {
        if (lanes_ok(port, lanes, 0x1)) {
            cr = true;
            break;
        }
        apply_adjust(port, lanes, lvl);
        ms_spin(2);
    }
    if (!cr) {
        kprintf(0, "[intel] DP clock recovery не завершён (порт %c, %u Mbps x%d)\r\n",
                'A' + port, mbps, lanes);
        return false;
    }
    b = 2;
    dpcd_write_full(port, 0x102, &b, 1); /* TRAINING_PATTERN_2 (channel EQ) */
    ms_spin(2);
    bool eq = false;
    for (int t = 0; t < 6; t++) {
        uint8_t al = 0;
        dpcd_read_full(port, 0x204, &al, 1);
        if (lanes_ok(port, lanes, 0x7) && (al & 1u)) {
            eq = true;
            break;
        }
        apply_adjust(port, lanes, lvl);
        ms_spin(2);
    }
    if (!eq) {
        kprintf(0, "[intel] DP channel EQ не завершён (порт %c)\r\n", 'A' + port);
        return false;
    }
    b = 0;
    dpcd_write_full(port, 0x102, &b, 1); /* pattern off */
    return true;
}

static uint64_t tp_ctl_reg(int port, int pipe) {
    if (g_ver >= 12)
        return 0x60540u + (uint32_t)pipe * 0x1000u; /* TGL+: per transcoder */
    return 0x64040u + (uint32_t)port * 0x100u;
}

static bool dp_port_up(int port, int pipe, uint32_t mbps, int lanes) {
    uint64_t bufctl = 0x64000u + (uint32_t)port * 0x100u;
    uint64_t tpctl = tp_ctl_reg(port, pipe);
    /* DDI_BUF_CTL: EMP/stagger прошивки сохраняем, ставим rate/width/enable */
    uint32_t v = mmio_read(bufctl);
    v &= ~((0xFu << 20) | (7u << 1));
    v |= (phy_rate_field(mbps) << 20) | ((uint32_t)(lanes - 1) << 1) |
         (1u << 31) | 1u; /* ENABLE | INIT_DISPLAY_DETECTED */
    mmio_write(bufctl, v);
    /* DP_TP_CTL: SST + enhanced frame + pattern TPS1 */
    v = mmio_read(tpctl);
    v &= ~((1u << 27) | (7u << 8));
    v |= (1u << 31) | (1u << 18);
    mmio_write(tpctl, v);
    ms_spin(1);
    if (!dp_link_train(port, mbps, lanes)) {
        v = mmio_read(tpctl);
        v &= ~(1u << 31);
        mmio_write(tpctl, v);
        v = mmio_read(bufctl);
        v &= ~(1u << 31);
        mmio_write(bufctl, v);
        return false;
    }
    /* нормальный видеопаттерн */
    v = mmio_read(tpctl);
    v &= ~(7u << 8);
    v |= (3u << 8); /* NORMAL */
    mmio_write(tpctl, v);
    /* TRANS_CLK_SEL: транскодер <- часы этого порта */
    uint64_t tcs = 0x46140u + (uint32_t)pipe * 4u;
    v = mmio_read(tcs);
    if (g_ver >= 12) {
        v &= ~(0xFu << 28);
        v |= ((uint32_t)(port + 1)) << 28;
    } else {
        v &= ~(7u << 29);
        v |= ((uint32_t)(port + 1)) << 29;
    }
    mmio_write(tcs, v);
    /* TRANS_DDI_FUNC_CTL: порт + SST + ширина линий + enable (BPC=8) */
    uint64_t tfc = 0x60400u + (uint32_t)pipe * 0x1000u;
    v = mmio_read(tfc);
    if (g_ver >= 12) {
        v &= ~((0xFu << 27) | (7u << 24) | (7u << 20) | (7u << 1));
        v |= ((uint32_t)(port + 1)) << 27;
    } else {
        v &= ~((7u << 28) | (7u << 24) | (7u << 20) | (7u << 1));
        v |= ((uint32_t)port) << 28;
    }
    v |= (2u << 24) | ((uint32_t)(lanes - 1) << 1) | (1u << 31);
    mmio_write(tfc, v);
    /* TGL+: снять DDI_CLK_OFF, если прошивка оставила часы порта выключенными */
    if (g_ver >= 12) {
        static const uint8_t offbits[4] = {10, 11, 24, 4}; /* ICL_DPCLKA_CFGCR0 */
        uint32_t offbit = 1u << offbits[port & 3];
        uint32_t dpc = mmio_read(0x164280u);
        if (dpc & offbit) {
            mmio_write(0x164280u, dpc & ~offbit);
            kprintf(0, "[intel] DPCLKA: снят DDI_CLK_OFF порта %c\r\n", 'A' + port);
        }
    }
    return true;
}

/* --- HDMI: EDID битбэнгом по GPIO (только диагностика; TMDS не обучаем) --- */
static uint64_t bb_reg;
static void bb_delay(void) { spin_iters(60); }
static void bb_dir(int clock_out, int data_out) {
    uint32_t v = mmio_read(bb_reg);
    v &= ~((1u << 1) | (1u << 9));
    if (clock_out)
        v |= (1u << 1);
    if (data_out)
        v |= (1u << 9);
    mmio_write(bb_reg, v);
}
static void bb_scl(int hi) {
    uint32_t v = mmio_read(bb_reg);
    v &= ~(1u << 3);
    if (hi)
        v |= (1u << 3);
    mmio_write(bb_reg, v);
}
static void bb_sda(int hi) {
    uint32_t v = mmio_read(bb_reg);
    v &= ~(1u << 11);
    if (hi)
        v |= (1u << 11);
    mmio_write(bb_reg, v);
}
static int bb_sda_in(void) { return (int)((mmio_read(bb_reg) >> 12) & 1u); }
static void bb_start(void) {
    bb_dir(1, 1);
    bb_sda(1);
    bb_scl(1);
    bb_delay();
    bb_sda(0);
    bb_delay();
    bb_scl(0);
}
static void bb_stop(void) {
    bb_dir(1, 0);
    bb_sda(0);
    bb_delay();
    bb_scl(1);
    bb_delay();
    bb_dir(1, 1);
    bb_sda(1);
}
static bool bb_write_byte(uint8_t b) {
    bb_dir(1, 1);
    for (int i = 7; i >= 0; i--) {
        bb_sda((b >> i) & 1);
        bb_delay();
        bb_scl(1);
        bb_delay();
        bb_scl(0);
    }
    bb_dir(1, 0);
    bb_delay();
    bb_scl(1);
    bb_delay();
    bool ack = (bb_sda_in() == 0);
    bb_scl(0);
    return ack;
}
static uint8_t bb_read_byte(bool nack) {
    uint8_t b = 0;
    bb_dir(1, 0);
    for (int i = 0; i < 8; i++) {
        bb_scl(1);
        bb_delay();
        b = (uint8_t)((b << 1) | (uint8_t)bb_sda_in());
        bb_scl(0);
        bb_delay();
    }
    bb_dir(1, 1);
    bb_sda(nack ? 1 : 0);
    bb_delay();
    bb_scl(1);
    bb_delay();
    bb_scl(0);
    bb_sda(1);
    return b;
}
static bool hdmi_edid_probe(int gpio_pin) {
    static const uint8_t magic[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    uint8_t buf[128];
    bb_reg = 0xC5010u + (uint32_t)gpio_pin * 4u; /* PCH_DISPLAY_BASE + GPIO */
    bb_dir(1, 1);
    bb_start();
    if (!bb_write_byte(0xA0) || !bb_write_byte(0)) {
        bb_stop();
        return false;
    }
    bb_start();
    if (!bb_write_byte(0xA1)) {
        bb_stop();
        return false;
    }
    for (int i = 0; i < 128; i++)
        buf[i] = bb_read_byte(i == 127);
    bb_stop();
    return memcmp(buf, magic, 8) == 0;
}

/* Поднять второй выход на транскодере B. Порты пробуем B, затем C. */
static bool cold_second_output(void) {
    const int pipe = 1; /* transcoder B всегда наш */
    for (int port = 1; port <= 2; port++) {
        uint8_t maxrate = 0, maxlane = 0;
        wells_on(port);
        if (dpcd_read_full(port, 0x001, &maxrate, 1) != 0 ||
            dpcd_read_full(port, 0x002, &maxlane, 1) != 0) {
            kprintf(0, "[intel] порт %c: DP-синк по AUX не отвечает (DPCD недоступен)\r\n",
                    'A' + port);
            continue;
        }
        uint32_t sink_mbps = maxrate == 0x1E ? 8100 : maxrate == 0x14 ? 5400 :
                             maxrate == 0x0A ? 2700 : 1620;
        int lanes = maxlane & 0x1F;
        if (lanes > 4)
            lanes = 4;
        if (lanes < 1)
            lanes = 1;
        kprintf(0, "[intel] порт %c: DP-синк найден (макс %u Mbps, линий %d)\r\n",
                'A' + port, sink_mbps, lanes);
        uint8_t edid[256];
        int nblocks = 0;
        if (!edid_read_aux(port, edid, sizeof(edid), &nblocks)) {
            kprintf(0, "[intel] порт %c: EDID по AUX не читается\r\n", 'A' + port);
            continue;
        }
        struct cold_mode modes[8];
        int nm = edid_modes(edid, nblocks, modes, 8);
        if (nm == 0) {
            kprintf(0, "[intel] порт %c: в EDID нет таймингов\r\n", 'A' + port);
            continue;
        }
        uint32_t pll = pll_link_mbps(port);
        if (!sink_supports(sink_mbps, pll)) {
            kprintf(0, "[intel] порт %c: частота PLL %u Mbps синку не подходит (макс %u) - пробую SPLL\r\n",
                    'A' + port, pll, sink_mbps);
            pll = try_spll(port, sink_mbps);
        }
        if (!pll || !sink_supports(sink_mbps, pll)) {
            kprintf(0, "[intel] порт %c: подходящую частоту линка получить не удалось (PLL=%u), пропуск\r\n",
                    'A' + port, pll);
            continue;
        }
        /* первый DTD, влезающий в линк: пиксельклок * 24 бит/пиксель, запас 5% */
        int pick = -1;
        uint64_t cap = (uint64_t)pll * (uint64_t)lanes * 1000000ull * 95 / 100;
        for (int i = 0; i < nm; i++) {
            uint64_t need = (uint64_t)modes[i].pc_khz * 1000ull * 24ull;
            if (need <= cap) {
                pick = i;
                break;
            }
        }
        if (pick < 0) {
            kprintf(0, "[intel] порт %c: ни один режим EDID не влезает в %u Mbps x%d - беру первый\r\n",
                    'A' + port, pll, lanes);
            pick = 0;
        }
        struct drm_mode_info *mode = &modes[pick].m;
        uint32_t pitch = (mode->width * 4u + 63u) & ~63u;
        uint64_t bytes = (uint64_t)pitch * mode->height;
        size_t pages = (size_t)((bytes + 4095) / 4096);
        size_t pow2 = 1;
        while (pow2 < pages)
            pow2 <<= 1;
        void *phys = pmm_alloc(pow2);
        if (!phys) {
            kprintf(0, "[intel] порт %c: pmm_alloc кадра %ux%u не удался\r\n", 'A' + port,
                    (unsigned)mode->width, (unsigned)mode->height);
            continue;
        }
        uint8_t *virt = (uint8_t *)((uint64_t)(uintptr_t)phys + pmm_get_hhdmoffset());
        memset(virt, 0, (size_t)bytes);
        if (!dp_port_up(port, pipe, pll, lanes)) {
            kprintf(0, "[intel] порт %c: обучение DP-линка не удалось\r\n", 'A' + port);
            pmm_free(phys, pow2);
            continue;
        }
        memset(&g_own_fb, 0, sizeof(g_own_fb));
        g_own_fb.address = virt;
        g_own_fb.width = mode->width;
        g_own_fb.height = mode->height;
        g_own_fb.pitch = pitch;
        g_own_fb.bpp = 32;
        g_own_fb.memory_model = LIMINE_FRAMEBUFFER_RGB;
        g_own_fb.red_mask_size = 8;   g_own_fb.red_mask_shift = 16;
        g_own_fb.green_mask_size = 8; g_own_fb.green_mask_shift = 8;
        g_own_fb.blue_mask_size = 8;  g_own_fb.blue_mask_shift = 0;
        g_fb[1] = &g_own_fb;
        g_fb_phys[1] = (uint64_t)(uintptr_t)phys;
        g_fb_swaprb[1] = false;
        g_own_pages = pow2;
        g_cold_mode = *mode;
        g_cold_mode_valid = true;
        g_second_own = true;
        g_nfb = 2;
        kprintf(0, "[intel] второй выход поднят вручную: порт %c pipe B %ux%u линк %u Mbps x%d\r\n",
                'A' + port, (unsigned)mode->width, (unsigned)mode->height, pll, lanes);
        return true;
    }
    /* DP нигде не нашёлся: HDMI хотя бы диагностируем (TMDS не обучаем) */
    if (hdmi_edid_probe(4)) /* DPB -> GPIO_4 */
        kprintf(0, "[intel] порт B: HDMI-монитор виден (EDID по GPIO есть), но TMDS-обучение не реализовано\r\n");
    if (hdmi_edid_probe(3)) /* DPC -> GPIO_3 */
        kprintf(0, "[intel] порт C: HDMI-монитор виден (EDID по GPIO есть), но TMDS-обучение не реализовано\r\n");
    return false;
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
    g_ver = devid_ver(g_devid);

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
        g_fb_phys[g_nfb] = (uint64_t)(uintptr_t)fb->address;
        ++g_nfb;
    }
    if (g_nfb == 0) {
        kprintf(0, "[intel] %04x: подходящих GOP-кадров нет\r\n", g_devid);
        return -1;
    }
    /* Шаг 2: прошивка дала один кадр - поднимаем второй выход сами. */
    if (g_nfb < 2 && g_gen8plus)
        cold_second_output();
    for (int i = 0; i < g_nfb; ++i) {
        if (i == 1 && g_second_own) continue; /* свой кадр: plane включит modeset в start */
        ensure_plane(i, g_fb[i]);
    }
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
    mmio_write(PLANE_SURF(crtc), (uint32_t)g_fb_phys[crtc]);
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
                dfb->phys = g_fb_phys[i];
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
            if (i == 1 && g_second_own && g_cold_mode_valid)
                mode = g_cold_mode; /* тайминги из EDID холодного выхода */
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
    if (g_second_own && g_own_pages) {
        pmm_free((void *)(uintptr_t)g_fb_phys[1], g_own_pages);
        g_own_pages = 0;
    }
    g_second_own = false;
    g_cold_mode_valid = false;
    g_ver = 0;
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
