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
#include <services/globaltimeservice.h>
#include <drv/drvm.h>
#include <drv/intel.h>
#include <limine.h>
#include <stb.h>
#include <drm/drm.h>
#include <mm/malloc.h>
#include <mm/pmm.h>
#include <errno.h>
#include <scheduler/scheduler.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/types.h>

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
   HDMI обучаем (TMDS): EDID битбэнгом GPIO, пиксельклок программируем
   в свободный PLL порта. На вер>=11 пробуем также USB-C DP alt-mode
   (TC-порты, MG/DKL PLL).
   ===================================================================== */

static void spin_iters(uint32_t n) {
    volatile uint32_t snk = 0;
    for (uint32_t i = 0; i < n; i++)
        snk ^= mmio_read(0x64010u); /* DP_AUX_CH_CTL_A: безвредное чтение */
    (void)snk;
}

static void ms_spin(uint32_t ms) { spin_iters(ms * 3000u); }

static void rmw_bits(uint64_t reg, uint32_t clear, uint32_t set) {
    mmio_write(reg, (mmio_read(reg) & ~clear) | set);
}

static bool poll_bit_set(uint64_t reg, uint32_t bit, uint32_t iters) {
    for (uint32_t i = 0; i < iters; i++)
        if (mmio_read(reg) & bit)
            return true;
    return false;
}

/* TRANS_CLK_SEL: транскодер получает часы порта */
static void trans_clock_sel(int port, int pipe) {
    uint64_t tcs = 0x46140u + (uint32_t)pipe * 4u;
    uint32_t v = mmio_read(tcs);
    if (g_ver >= 12) {
        v &= ~(0xFu << 28);
        v |= ((uint32_t)(port + 1)) << 28;
    } else {
        v &= ~(7u << 29);
        v |= ((uint32_t)(port + 1)) << 29;
    }
    mmio_write(tcs, v);
}

/* ICL+: снять DDI_CLK_OFF combo-порта в DPCLKA_CFGCR0 */
static void clear_dpclka_off_combo(int port) {
    if (g_ver < 11)
        return;
    static const uint8_t bits[4] = {10, 11, 24, 4}; /* ICL_DPCLKA_CFGCR0_DDI_CLK_OFF */
    rmw_bits(0x164280u, 1u << bits[port & 3], 0);
}

/* ICL+: снять TC_CLK_OFF TC-порта в DPCLKA_CFGCR0 */
static void clear_dpclka_off_tc(int tc) {
    if (g_ver < 11)
        return;
    uint32_t bit = tc < 3 ? (1u << (tc + 12)) : (1u << (tc - 3 + 21));
    rmw_bits(0x164280u, bit, 0);
}

static bool pw_on(uint32_t reg, int idx, const char *what) {
    uint32_t req = 2u << (2 * idx);
    uint32_t state = 1u << (2 * idx);
    mmio_write(reg, mmio_read(reg) | req);
    /* STATE поднимается за микросекунды..миллисекунды; 200k спин-чтений
       на well'е, который подняться не может, жёг заметное время на каждом
       мёртвом порту. 30k чтений - с многократным запасом. */
    for (int i = 0; i < 30000; i++)
        if (mmio_read(reg) & state)
            return true;
    kprintf(0, "[intel] power well %s (reg %05x idx %d): STATE не поднялся, val=%08x\r\n",
            what, reg, idx, mmio_read(reg));
    return false;
}

static void wells_on(int port) {
    /* DRIVER-set регистры (upstream intel_display_power_well.c: запрос и STATE
       живут в .driver). BIOS-set CTL1 на ADL/RPL well не поднимает. */
    if (g_ver >= 11) {
        pw_on(0x45454u, port, "ddi-io"); /* ICL_PWR_WELL_CTL_DDI2: DDI_A=0.. */
        pw_on(0x45444u, port, "aux-io"); /* ICL_PWR_WELL_CTL_AUX2: AUX_A=0.. */
    } else {
        pw_on(0x45404u, port == 0 ? 1 : port + 1, "ddi-io"); /* HSW_PWR_WELL_CTL2: B=2, C=3 */
        pw_on(0x45404u, 15, "pw2");                          /* SKL PW_2: AUX C..F */
        pw_on(0x45404u, 14, "pw1");                          /* SKL PW_1: AUX A/B (без неё AUX B мёртв) */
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
static void aux_fail_log(int port, const char *what, uint32_t st) {
    static uint8_t fails[8];
    if (port < 0 || port >= 8)
        return;
    if (fails[port]++ >= 3)
        return;
    kprintf(0, "[intel] AUX порт %d: %s (CTL=%08x)\r\n", port, what, st);
}

static int aux_xfer(int port, const uint8_t *send, int send_len, uint8_t *recv, int recv_cap) {
    uint32_t ctl = 0x64010u + (uint32_t)port * 0x100u;
    uint32_t data = 0x64014u + (uint32_t)port * 0x100u;
    uint32_t st = mmio_read(ctl);
    int guard = 0;
    /* Бюджет поллинга - в чтениях MMIO: движок AUX освобождается за
       миллисекунды; сотни тысяч чтений на мёртвом движке жгли секунды. */
    while ((st & (1u << 31)) && guard++ < 20000)
        st = mmio_read(ctl);
    if (st & (1u << 31)) {
        aux_fail_log(port, "движок занят чужим обменом", st);
        return -1; /* движок занят чужим обменом - не трогаем */
    }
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
    /* Аппаратный таймаут ответа AUX - единицы мс; 60k чтений хватит с запасом. */
    while ((st & (1u << 31)) && guard++ < 60000)
        st = mmio_read(ctl);
    if (st & (1u << 31)) {
        aux_fail_log(port, "таймаут ожидания SEND_BUSY", st);
        return -1; /* завис: поля при SEND_BUSY менять нельзя */
    }
    mmio_write(ctl, st | (1u << 30) | (1u << 29) | (1u << 28) | (1u << 25));
    if (st & ((1u << 28) | (1u << 25))) {
        aux_fail_log(port, "таймаут/ошибка приёма", st);
        return -1; /* timeout / receive error */
    }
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

static int dpcd_read_tries(int port, uint32_t addr, uint8_t *buf, int len, int tries) {
    int done = 0;
    while (done < len) {
        int r = -1;
        for (int t = 0; t < tries && r < 0; t++) {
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

static int dpcd_read_full(int port, uint32_t addr, uint8_t *buf, int len) {
    return dpcd_read_tries(port, addr, buf, len, 8);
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
    return dco / (5u * p0 * p1 * p2) / 100u; /* Mbps = port_clock/100 */
}

static uint32_t combo_cfgcr_mbps(uint32_t cfg0_addr) { /* ICL/TGL combo PLL */
    uint32_t c0 = mmio_read(cfg0_addr);
    uint32_t c1 = mmio_read(cfg0_addr + 4);
    uint32_t p0v = (c1 >> 2) & 0xFu;
    uint32_t p0 = (p0v == 1) ? 2 : (p0v == 2) ? 3 : (p0v == 4) ? 5 : (p0v == 8) ? 7 : 0;
    uint32_t p2f = (c1 >> 6) & 7u;
    uint32_t p2 = p2f == 1 ? 1 : p2f == 2 ? 2 : p2f == 4 ? 3 : 0; /* KDIV_3 поле=4 */
    uint32_t p1 = (c1 & (1u << 9)) ? ((c1 >> 10) & 0xFFu) : 1;
    if (!p0 || !p1 || !p2)
        return 0;
    uint32_t frac = (c0 >> 10) & 0x7FFFu; /* ref=24 МГц: WA 38.4 МГц не действует */
    uint32_t dco = (c0 & 0x3FFu) * 24000u + (frac * 24000u) / 0x8000u;
    return dco / (5u * p0 * p1 * p2) / 100u; /* Mbps = port_clock/100 */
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
    return (refclk * nn / 10u) / (pd * r) * 2u / 100u; /* Mbps = port_clock/100 */
}

static uint32_t spll_mbps_read(void) {
    uint32_t f = (mmio_read(0x46020u) >> 26) & 3u;
    return f == 0 ? 1620 : f == 1 ? 2700 : f == 2 ? 5400 : 0;
}

static uint32_t mg_mbps(int tc) { /* ICL MG PLL: tc 0=TC1, 1=TC2 */
    uint32_t d0 = mmio_read(0x168A00u + (uint32_t)tc * 0x1000u);
    uint32_t d1 = mmio_read(0x168A04u + (uint32_t)tc * 0x1000u);
    uint32_t hs = mmio_read(0x1688D4u + (uint32_t)tc * 0x1000u);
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
    return (uint32_t)(tmp / 100u); /* Mbps = port_clock/100 */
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
        /* ICL: combo DPLL0/1 выбираются полями DPCLKA_CFGCR0 (2 бита на порт) */
        uint32_t dpc = mmio_read(0x164280u);
        uint32_t sel = (dpc >> ((uint32_t)(port & 3) * 2u)) & 3u;
        if (sel <= 1)
            return combo_cfgcr_mbps(0x164000u + sel * 0x80u);
        return 0;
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

/* tc<0: combo-порт; tc>=0: USB-C TC-порт (port тогда равен 3+tc) */
static bool dp_port_up(int port, int pipe, uint32_t mbps, int lanes, int tc) {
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
    trans_clock_sel(port, pipe);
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
    /* ICL+: снять DDI_CLK_OFF, если прошивка оставила часы порта выключенными */
    if (tc >= 0)
        clear_dpclka_off_tc(tc);
    else
        clear_dpclka_off_combo(port);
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
static bool bb_scl_release(void) { /* SCL hi + ожидание освобождения линии слейвом */
    bb_scl(1);
    for (int i = 0; i < 1200; i++)
        if (mmio_read(bb_reg) & (1u << 4))
            return true;
    return false; /* линия не отпущена: пин мёртв/закорочен - транзакцию рвём */
}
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
        if (!bb_scl_release())
            return false; /* SCL не отпустился: дальше биты не идут */
        bb_delay();
        bb_scl(0);
    }
    bb_dir(1, 0);
    bb_delay();
    if (!bb_scl_release())
        return false;
    bb_delay();
    bool ack = (bb_sda_in() == 0);
    bb_scl(0);
    return ack;
}
static int bb_read_byte(bool nack) {
    uint8_t b = 0;
    bb_dir(1, 0);
    for (int i = 0; i < 8; i++) {
        if (!bb_scl_release())
            return -1; /* SCL умер: не читаем оставшиеся байты впустую */
        bb_delay();
        b = (uint8_t)((b << 1) | (uint8_t)bb_sda_in());
        bb_scl(0);
        bb_delay();
    }
    bb_dir(1, 1);
    bb_sda(nack ? 1 : 0);
    bb_delay();
    if (!bb_scl_release())
        return -1;
    bb_delay();
    bb_scl(0);
    bb_sda(1);
    return b;
}
/* Индекс GPIO-регистра DDC-пинов порта (upstream intel_gmbus.c pin maps):
   BDW/LPT и SKL/SPT: dpb=4 dpc=3 dpd=5 (dpa - только eDP panel);
   ICL+ (ICP и новее): dpa=1 dpb=2 dpc=3 dpd=4. -1 = пинов нет/не знаем. */
static int hdmi_ddc_gpio(int port) {
    if (g_ver >= 11)
        return port <= 3 ? port + 1 : -1;
    if (port == 1) return 4;
    if (port == 2) return 3;
    if (port == 3) return 5;
    return -1;
}

static int g_ddc_gen_now;
static int g_ddc_dead_gen[16]; /* поколение cold-раунда, в котором пин уже сдох */

static bool hdmi_edid_read_raw(int gpio_pin, uint8_t *edid, int cap, int *nblocks_out) {
    static const uint8_t magic[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    bb_reg = 0xC5010u + (uint32_t)gpio_pin * 4u; /* PCH_DISPLAY_BASE + GPIO */
    {
        uint32_t gv = mmio_read(bb_reg);
        if (gv == 0 || gv == 0xFFFFFFFFu) {
            kprintf(0, "[intel] HDMI EDID: GPIO %d регистр %05x мёртв (%08x) - пины недоступны\r\n",
                    gpio_pin, (unsigned)bb_reg, gv);
            return false;
        }
    }
    bb_dir(1, 1);
    *nblocks_out = 0;
    for (int blk = 0; blk < 2; blk++) {
        int base = blk * 128;
        if (base + 128 > cap)
            break;
        bool last_block = (blk == 1); /* блок0: NACK на байте 127 допустим, STOP завершает */
        bb_start();
        if (!bb_write_byte(0xA0) || !bb_write_byte((uint8_t)base)) {
            bb_stop();
            return *nblocks_out >= 1;
        }
        bb_start();
        if (!bb_write_byte(0xA1)) {
            bb_stop();
            return *nblocks_out >= 1;
        }
        for (int i = 0; i < 128; i++) {
            int v = bb_read_byte(last_block && i == 127);
            if (v < 0) {
                bb_stop();
                return *nblocks_out >= 1;
            }
            edid[base + i] = (uint8_t)v;
        }
        bb_stop();
        if (blk == 0) {
            uint8_t sum = 0;
            if (memcmp(edid, magic, 8) != 0)
                return false;
            for (int i = 0; i < 128; i++)
                sum = (uint8_t)(sum + edid[i]);
            if (sum != 0)
                return false;
            *nblocks_out = 1;
            if (edid[126] == 0)
                break;
        } else {
            *nblocks_out = 2;
        }
    }
    return *nblocks_out >= 1;
}

static bool hdmi_edid_read(int gpio_pin, uint8_t *edid, int cap, int *nblocks_out) {
    if (gpio_pin >= 0 && gpio_pin < 16 && g_ddc_dead_gen[gpio_pin] == g_ddc_gen_now)
        return false; /* в этом раунде пин уже пробовали - не жжём время заново */
    bool ok = hdmi_edid_read_raw(gpio_pin, edid, cap, nblocks_out);
    if (!ok && gpio_pin >= 0 && gpio_pin < 16)
        g_ddc_dead_gen[gpio_pin] = g_ddc_gen_now;
    return ok;
}

static bool hdmi_edid_probe(int gpio_pin) {
    uint8_t buf[128];
    int nb = 0;
    return hdmi_edid_read(gpio_pin, buf, sizeof(buf), &nb);
}

/* =====================================================================
   Программирование PLL для холодного поднятия выходов, у которых
   прошивка не оставила подходящую частоту (DP с несовпадающей
   частотой, HDMI с пиксельклоком TMDS, TC alt-mode на MG/DKL).
   Чужие активные PLL не трогаем: выбирается свободный источник,
   результат проверяется чтением частоты обратно.
   Единицы везде - symbol clock в кГц (DP: линк/2, HDMI: пиксельклок).
   В upstream-калькуляторах port_clock для DP равен symbol_khz/5
   (линк 5.4G -> 540000), для HDMI - пиксельклоку в кГц как есть.
   ===================================================================== */

static uint64_t abs_diff64(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

struct wrpll_params {
    uint32_t dco_integer;
    uint32_t dco_fraction;
    uint32_t qdiv_ratio;
    uint32_t qdiv_mode;
    uint32_t kdiv_field;
    uint32_t pdiv_field;
    uint32_t central_field; /* только SKL cfgcr2 */
};

/* Свободный WRPLL (порт не port): PORT_CLK_SEL значение 4/5 или -1 */
static int wrpll_free_sel(int port) {
    static const uint8_t cand[2] = {4, 5};
    for (int i = 0; i < 2; i++) {
        bool used = false;
        for (int p = 0; p < 3; p++) {
            if (p == port)
                continue;
            if (((mmio_read(0x46100u + (uint32_t)p * 4u) >> 29) & 7u) == cand[i])
                used = true;
        }
        if (!used)
            return cand[i];
    }
    return -1;
}

/* --- SKL..CML: расчёт WRPLL (cfgcr1/2) --- */
struct skl_ctx {
    uint64_t min_deviation;
    uint64_t central_freq;
    uint64_t dco_freq;
    unsigned int p;
};

static void skl_try_divider(struct skl_ctx *ctx, uint64_t central_freq,
                            uint64_t dco_freq, unsigned int divider) {
    uint64_t deviation = (10000ull * abs_diff64(dco_freq, central_freq)) / central_freq;
    if (dco_freq >= central_freq) {
        if (deviation < 100 && deviation < ctx->min_deviation) {
            ctx->min_deviation = deviation;
            ctx->central_freq = central_freq;
            ctx->dco_freq = dco_freq;
            ctx->p = divider;
        }
    } else if (deviation < 600 && deviation < ctx->min_deviation) {
        ctx->min_deviation = deviation;
        ctx->central_freq = central_freq;
        ctx->dco_freq = dco_freq;
        ctx->p = divider;
    }
}

static void skl_get_multipliers(unsigned int p, unsigned int *p0,
                                unsigned int *p1, unsigned int *p2) {
    *p0 = *p1 = *p2 = 0;
    if (p % 2 == 0) {
        unsigned int half = p / 2;
        if (half == 1 || half == 2 || half == 3 || half == 5) { *p0 = 2; *p1 = 1; *p2 = half; }
        else if (half % 2 == 0) { *p0 = 2; *p1 = half / 2; *p2 = 2; }
        else if (half % 3 == 0) { *p0 = 3; *p1 = half / 3; *p2 = 2; }
        else if (half % 7 == 0) { *p0 = 7; *p1 = half / 7; *p2 = 2; }
    } else if (p == 3 || p == 9) { *p0 = 3; *p1 = 1; *p2 = p / 3; }
    else if (p == 5 || p == 7) { *p0 = p; *p1 = 1; *p2 = 1; }
    else if (p == 15) { *p0 = 3; *p1 = 1; *p2 = 5; }
    else if (p == 21) { *p0 = 7; *p1 = 1; *p2 = 3; }
    else if (p == 35) { *p0 = 7; *p1 = 1; *p2 = 5; }
}

static void skl_params_populate(struct wrpll_params *pr, uint64_t afe_hz, int ref_khz,
                                uint64_t central_hz, uint32_t p0, uint32_t p1, uint32_t p2) {
    uint64_t dco_freq;
    pr->central_field = central_hz == 9600000000ull ? 0 : central_hz == 9000000000ull ? 1 : 3;
    pr->pdiv_field = p0 == 1 ? 0 : p0 == 2 ? 1 : p0 == 3 ? 2 : 4;
    pr->kdiv_field = p2 == 5 ? 0 : p2 == 2 ? 1 : p2 == 3 ? 2 : 3;
    pr->qdiv_ratio = p1;
    pr->qdiv_mode = p1 == 1 ? 0 : 1;
    dco_freq = (uint64_t)p0 * p1 * p2 * afe_hz;
    pr->dco_integer = (uint32_t)(dco_freq / ((uint64_t)ref_khz * 1000ull));
    pr->dco_fraction = (uint32_t)(((dco_freq / (uint64_t)(ref_khz / 1000) -
                                     (uint64_t)pr->dco_integer * 1000000ull) * 0x8000ull) / 1000000ull);
}

static bool skl_calculate_wrpll(uint32_t uport_khz, struct wrpll_params *out) {
    static const uint64_t dco_central[3] = {8400000000ull, 9000000000ull, 9600000000ull};
    static const uint8_t even_div[] = {4,6,8,10,12,14,16,18,20,24,28,30,32,36,40,42,44,
                                       48,52,54,56,60,64,66,68,70,72,76,78,80,84,88,90,92,96,98};
    static const uint8_t odd_div[] = {3,5,7,9,15,21,35};
    const uint8_t *lists[2] = {even_div, odd_div};
    const int counts[2] = {36, 7};
    uint64_t afe = (uint64_t)uport_khz * 1000ull * 5ull; /* AFE clock, Гц */
    struct skl_ctx ctx;
    ctx.min_deviation = ~0ull;
    ctx.central_freq = 0;
    ctx.dco_freq = 0;
    ctx.p = 0;
    for (int d = 0; d < 2; d++) {
        for (int c = 0; c < 3; c++) {
            for (int i = 0; i < counts[d]; i++) {
                skl_try_divider(&ctx, dco_central[c],
                                (uint64_t)lists[d][i] * afe, lists[d][i]);
                if (ctx.min_deviation == 0)
                    goto done;
            }
        }
        if (d == 0 && ctx.p)
            break;
    }
done:
    if (!ctx.p)
        return false;
    uint32_t p0, p1, p2;
    skl_get_multipliers(ctx.p, &p0, &p1, &p2);
    if (!p0 || !p1 || !p2)
        return false;
    skl_params_populate(out, afe, 24000, ctx.central_freq, p0, p1, p2);
    return true;
}

static uint32_t link_rate_code(uint32_t symbol_khz) { /* DPLL_CTRL1 LINK_RATE */
    return symbol_khz == 2700000 ? 0 : symbol_khz == 1350000 ? 1 :
           symbol_khz == 810000 ? 2 : symbol_khz == 1620000 ? 3 :
           symbol_khz == 1080000 ? 4 : symbol_khz == 2160000 ? 5 : 0;
}

static bool skl_program(int port, uint32_t symbol_khz, bool is_dp) {
    if (is_dp) {
        /* Сначала LCPLL-селект: фиксированные частоты, чужие PLL не трогаются */
        uint32_t sel = symbol_khz == 810000 ? 2 : symbol_khz == 1350000 ? 1 :
                       symbol_khz == 2700000 ? 0 : 99;
        if (sel != 99) {
            rmw_bits(0x46100u + (uint32_t)port * 4u, 7u << 29, sel << 29);
            if (pll_link_mbps(port) * 1000u == symbol_khz * 2u) {
                kprintf(0, "[intel] порт %c: DP частота выбрана LCPLL-селектом\r\n", 'A' + port);
                return true;
            }
        }
    }
    int selval = wrpll_free_sel(port);
    if (selval < 0) {
        kprintf(0, "[intel] порт %c: свободного WRPLL нет (заняты другим выходом)\r\n", 'A' + port);
        return false;
    }
    int id = selval == 4 ? 2 : 3; /* shared id: WRPLL1=DPLL2, WRPLL2=DPLL3 */
    struct wrpll_params pr;
    memset(&pr, 0, sizeof(pr));
    if (!skl_calculate_wrpll(is_dp ? symbol_khz / 5 : symbol_khz, &pr)) {
        kprintf(0, "[intel] порт %c: WRPLL не считается для %u kHz\r\n", 'A' + port, symbol_khz);
        return false;
    }
    uint32_t ctrl1_6 = is_dp ? (1u | (link_rate_code(symbol_khz) << 1))
                             : (1u | (1u << 5)); /* OVERRIDE | (HDMI_MODE) */
    rmw_bits(0x6C058u, 0x3Fu << (id * 6), ctrl1_6 << (id * 6)); /* DPLL_CTRL1 */
    mmio_write(0x6C040u + 8u * (uint32_t)(id - 1),
               (1u << 31) | (pr.dco_fraction << 9) | pr.dco_integer);
    mmio_write(0x6C044u + 8u * (uint32_t)(id - 1),
               (pr.qdiv_ratio << 8) | (pr.qdiv_mode << 7) |
               (pr.kdiv_field << 5) | (pr.pdiv_field << 2) | pr.central_field);
    (void)mmio_read(0x6C040u + 8u * (uint32_t)(id - 1));
    rmw_bits(id == 2 ? 0x46040u : 0x46060u, 0, 1u << 31); /* ctl ENABLE */
    if (!poll_bit_set(0x6C060u, 1u << (id * 8), 1000000)) {
        kprintf(0, "[intel] порт %c: DPLL%d не залочился\r\n", 'A' + port, id);
        return false;
    }
    rmw_bits(0x46100u + (uint32_t)port * 4u, 7u << 29, (uint32_t)selval << 29);
    return true;
}

/* --- BDW: расчёт WRPLL_CTL --- */
static unsigned int hsw_budget(uint32_t clock_hz) {
    switch (clock_hz) {
    case 74250000: case 81000000: case 81081000: case 89012000: case 89100000:
    case 108000000: case 108108000: case 111264000: case 111375000:
    case 148352000: case 148500000: case 162000000: case 162162000:
    case 222525000: case 222750000: case 296703000: case 297000000:
        return 0;
    case 233500000: case 245250000: case 247750000: case 253250000: case 298000000:
        return 1500;
    case 169128000: case 169500000: case 179500000: case 202000000:
        return 2000;
    case 256250000: case 262500000: case 270000000: case 272500000: case 273750000:
    case 280750000: case 281250000: case 286000000: case 291750000:
        return 4000;
    case 267250000: case 268500000:
        return 5000;
    default:
        return 1000;
    }
}

struct hsw_rnp { unsigned int p, n2, r2; };

static void hsw_update_rnp(uint64_t freq2k, unsigned int budget, unsigned int r2,
                           unsigned int n2, unsigned int p, struct hsw_rnp *best) {
    uint64_t a, b, c, d, diff, diff_best;
    if (best->p == 0) {
        best->p = p; best->n2 = n2; best->r2 = r2;
        return;
    }
    a = freq2k * budget * p * r2;
    b = freq2k * budget * best->p * best->r2;
    diff = abs_diff64(freq2k * p * r2, 5400000ull * n2);
    diff_best = abs_diff64(freq2k * best->p * best->r2, 5400000ull * best->n2);
    c = 1000000ull * diff;
    d = 1000000ull * diff_best;
    if (a < c && b < d) {
        if ((uint64_t)best->p * best->r2 * diff < (uint64_t)p * r2 * diff_best) {
            best->p = p; best->n2 = n2; best->r2 = r2;
        }
    } else if (a >= c && b < d) {
        best->p = p; best->n2 = n2; best->r2 = r2;
    } else if (a >= c && b >= d) {
        if ((uint64_t)n2 * best->r2 * best->r2 > (uint64_t)best->n2 * r2 * r2) {
            best->p = p; best->n2 = n2; best->r2 = r2;
        }
    }
}

static bool hsw_calculate_wrpll(uint32_t uport_khz, unsigned *r2o, unsigned *n2o, unsigned *po) {
    uint64_t freq2k = (uint64_t)uport_khz * 1000ull / 100;
    unsigned int budget = hsw_budget(uport_khz * 1000u);
    struct hsw_rnp best;
    best.p = 0; best.n2 = 0; best.r2 = 0;
    if (freq2k == 5400000ull) {
        *n2o = 2; *po = 1; *r2o = 2;
        return true;
    }
    for (unsigned int r2 = 2700u * 2 / 400 + 1; r2 <= 2700u * 2 / 48; r2++)
        for (unsigned int n2 = 2400u * r2 / 2700 + 1; n2 <= 4800u * r2 / 2700; n2++)
            for (unsigned int p = 2; p <= 64; p += 2)
                hsw_update_rnp(freq2k, budget, r2, n2, p, &best);
    if (!best.p)
        return false;
    *r2o = best.r2; *n2o = best.n2; *po = best.p;
    return true;
}

static bool bdw_program(int port, uint32_t symbol_khz, bool is_dp) {
    if (is_dp) {
        uint32_t sel = symbol_khz == 810000 ? 2 : symbol_khz == 1350000 ? 1 :
                       symbol_khz == 2700000 ? 0 : 99;
        if (sel != 99) {
            rmw_bits(0x46100u + (uint32_t)port * 4u, 7u << 29, sel << 29);
            if (pll_link_mbps(port) * 1000u == symbol_khz * 2u)
                return true;
        }
    }
    int selval = wrpll_free_sel(port);
    if (selval < 0)
        return false;
    unsigned r2, n2, p;
    if (!hsw_calculate_wrpll(is_dp ? symbol_khz / 5 : symbol_khz, &r2, &n2, &p))
        return false;
    uint64_t reg = selval == 4 ? 0x46040u : 0x46060u;
    mmio_write(reg, (1u << 31) | (3u << 28) | r2 | (p << 8) | (n2 << 16));
    (void)mmio_read(reg);
    spin_iters(400);
    rmw_bits(0x46100u + (uint32_t)port * 4u, 7u << 29, (uint32_t)selval << 29);
    return true;
}

/* --- ICL/TGL: MG (ver11) и DKL (ver12+) расчёт --- */
struct mg_state {
    uint32_t refclkin_ctl, coreclkctl1, hsclkctl;
    uint32_t div0, div1, lf, frac_lock, ssc, bias, tdc_coldst;
};

static bool mg_find_divisors(uint32_t clock_khz, bool is_dp, bool is_dkl,
                             uint32_t *dco_out, struct mg_state *st) {
    static const uint8_t div1_vals[] = {7, 5, 3, 2};
    uint32_t dco_min = is_dp ? 8100000u : 7992000u;
    uint32_t dco_max = is_dp ? 8100000u : 10000000u;
    for (unsigned i = 0; i < 4; i++) {
        int div1 = div1_vals[i];
        for (int div2 = 10; div2 > 0; div2--) {
            uint32_t dco = (uint32_t)div1 * (uint32_t)div2 * clock_khz * 5u;
            uint32_t a_divratio, tlinedrv, inputsel, hsdiv;
            if (dco < dco_min || dco > dco_max)
                continue;
            if (div2 >= 2) {
                a_divratio = is_dp ? 10 : 5;
                tlinedrv = is_dkl ? 1 : 2;
            } else {
                a_divratio = 5;
                tlinedrv = 0;
            }
            inputsel = is_dp ? 0 : 1;
            hsdiv = div1 == 2 ? (0u << 12) : div1 == 3 ? (1u << 12) :
                    div1 == 5 ? (2u << 12) : (3u << 12);
            *dco_out = dco;
            st->refclkin_ctl = 1u << 8; /* OD_2_MUX(1) */
            st->coreclkctl1 = a_divratio << 8;
            st->hsclkctl = (tlinedrv << 14) | (inputsel << 16) | hsdiv |
                           ((uint32_t)div2 << 8);
            return true;
        }
    }
    return false;
}

static bool mg_calc_state(uint32_t uport_khz, bool is_dp, bool is_dkl, struct mg_state *st) {
    uint32_t dco;
    memset(st, 0, sizeof(*st));
    if (!mg_find_divisors(uport_khz, is_dp, is_dkl, &dco, st))
        return false;
    uint32_t m1div = 2;
    uint32_t m2int = dco / (24000u * m1div);
    if (m2int > 255) {
        if (!is_dkl) {
            m1div = 4;
            m2int = dco / (24000u * m1div);
        }
        if (m2int > 255)
            return false;
    }
    uint32_t rem = dco % (24000u * m1div);
    uint32_t m2frac = (uint32_t)(((uint64_t)rem * (1ull << 22)) / (24000ull * m1div));
    uint32_t iref_trim = 25; /* 24 МГц */
    uint32_t tdc = (2u * 1000u * 100000u * 10u / (132u * 24000u) + 5u) / 10u;
    uint32_t feedfw = rem > 0
        ? (uint32_t)((uint64_t)m1div * 1000000ull * 100ull / ((uint64_t)dco * 3 / 10))
        : 0;
    uint32_t prop = dco >= 9000000u ? 5 : 4;
    uint32_t intc = dco >= 9000000u ? 10 : 8;
    if (is_dkl) {
        st->div0 = (intc << 16) | (prop << 12) | (m1div << 8) | m2int;
        st->div1 = (iref_trim << 16) | tdc;
        st->ssc = (1u << 29) | (4u << 11); /* iref_ndiv=1, steplen=0, stepnum=4 */
        st->bias = (m2frac ? (1u << 30) : 0) | (m2frac << 8);
        st->tdc_coldst = feedfw; /* stepsize=0 */
    } else {
        st->div0 = (rem ? (1u << 30) : 0) | (m2frac << 8) | m2int;
        st->div1 = (1u << 16) | (1u << 12) | (1u << 4) | m1div;
        st->lf = (tdc << 24) | (1u << 20) | (1u << 16) | (intc << 8) | prop;
        st->frac_lock = (1u << 18) | (1u << 16) | (10u << 11) | (1u << 10) | feedfw |
                        (rem ? (1u << 8) : 0);
        st->ssc = (2u << 26) | (4u << 10) | (1u << 9); /* TYPE=2, STEPNUM=4, FLLEN */
        st->tdc_coldst = (1u << 27) | (2u << 17) | (1u << 16) | (1u << 2) | 3u;
        st->bias = (3u << 30) | (0x3Fu << 24) | (10u << 16) | (1u << 15) |
                   (12u << 8) | (4u << 5) | iref_trim;
    }
    return true;
}

static void mg_write_state(int tc, const struct mg_state *st) {
    uint32_t base = 0x168A00u + (uint32_t)tc * 0x1000u;
    rmw_bits(0x16892Cu + (uint32_t)tc * 0x1000u, 0x7u << 8, st->refclkin_ctl);
    rmw_bits(0x1688D8u + (uint32_t)tc * 0x1000u, 0xFFu << 8, st->coreclkctl1);
    rmw_bits(0x1688D4u + (uint32_t)tc * 0x1000u,
             (0x3u << 14) | (1u << 16) | (0x3u << 12) | (0xFu << 8), st->hsclkctl);
    mmio_write(base, st->div0);
    mmio_write(base + 4, st->div1);
    mmio_write(base + 8, st->lf);
    mmio_write(base + 12, st->frac_lock);
    mmio_write(base + 16, st->ssc);
    rmw_bits(base + 20, ~0u, st->bias);
    rmw_bits(base + 24, ~0u, st->tdc_coldst);
    (void)mmio_read(base + 24);
}

/* DKL: банк выбирается HIP-индексом, адрес = база PHY + (offset & 0xFFF) */
static void dkl_set_bank(int tc, uint32_t bank) {
    uint32_t reg = tc < 4 ? 0x1010A0u : 0x1010A4u;
    uint32_t shift = 8u * (uint32_t)(tc & 3);
    rmw_bits(reg, 0xFu << shift, (bank & 0xFu) << shift);
}
static uint64_t dkl_addr(int tc, uint32_t off) {
    return 0x168000u + (uint32_t)tc * 0x1000u + (off & 0xFFFu);
}
static uint32_t dkl_rd(int tc, uint32_t off) {
    dkl_set_bank(tc, (off >> 12) & 0xFu);
    return mmio_read(dkl_addr(tc, off));
}
static void dkl_rmw(int tc, uint32_t off, uint32_t clear, uint32_t set) {
    dkl_set_bank(tc, (off >> 12) & 0xFu);
    rmw_bits(dkl_addr(tc, off), clear, set);
}

static void dkl_write_state(int tc, const struct mg_state *st) {
    dkl_rmw(tc, 0x212Cu, 0x7u << 8, st->refclkin_ctl);
    dkl_rmw(tc, 0x20D8u, 0xFFu << 8, st->coreclkctl1);
    dkl_rmw(tc, 0x20D4u, (0x3u << 14) | (1u << 16) | (0x3u << 12) | (0xFu << 8),
            st->hsclkctl);
    dkl_rmw(tc, 0x2200u, 0x1FFFFFu, st->div0);
    dkl_rmw(tc, 0x2204u, (0x1Fu << 16) | 0xFFu, st->div1);
    dkl_rmw(tc, 0x2210u, (0x7u << 29) | (0xFFu << 16) | (0x7u << 11) | (1u << 9),
            st->ssc);
    dkl_rmw(tc, 0x2214u, (1u << 30) | (0x3FFFFFu << 8), st->bias);
    dkl_rmw(tc, 0x2218u, (0xFFu << 8) | 0xFFu, st->tdc_coldst);
    (void)dkl_rd(tc, 0x2218u);
}

static uint32_t dkl_mbps(int tc) {
    uint32_t d0 = dkl_rd(tc, 0x2200);
    uint32_t bias = dkl_rd(tc, 0x2214);
    uint32_t hs = dkl_rd(tc, 0x20D4);
    uint32_t m1 = (d0 >> 8) & 0xFu;
    uint32_t m2i = d0 & 0xFFu;
    uint32_t m2f = (bias & (1u << 30)) ? ((bias >> 8) & 0x3FFFFFu) : 0;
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
    return (uint32_t)(tmp / 100ull); /* Mbps = port_clock/100 */
}

/* Запрограммировать MG/DKL PHY tc под symbol_khz (power -> запись -> enable; лок) */
static bool mg_program_tc(int tc, uint32_t symbol_khz, bool is_dp) {
    bool is_dkl = g_ver >= 12;
    struct mg_state st;
    if (!mg_calc_state(is_dp ? symbol_khz / 5 : symbol_khz, is_dp, is_dkl, &st)) {
        kprintf(0, "[intel] TC%d: MG/DKL не считается для %u kHz\r\n", tc + 1, symbol_khz);
        return false;
    }
    bool adlp = g_devid >= 0x4600 && g_devid <= 0x46FF;
    uint32_t enreg = adlp ? 0x46038u + 8u * (uint32_t)tc : 0x46030u + 4u * (uint32_t)tc;
    rmw_bits(enreg, 0, 1u << 27); /* POWER_ENABLE */
    if (!poll_bit_set(enreg, 1u << 26, 300000)) {
        kprintf(0, "[intel] TC%d: MG/DKL power не поднялся\r\n", tc + 1);
        return false;
    }
    if (is_dkl)
        dkl_write_state(tc, &st);
    else
        mg_write_state(tc, &st);
    rmw_bits(enreg, 0, 1u << 31); /* ENABLE */
    if (!poll_bit_set(enreg, 1u << 30, 600000)) {
        kprintf(0, "[intel] TC%d: MG/DKL не залочился\r\n", tc + 1);
        return false;
    }
    return true;
}

/* --- TGL+: combo PLL (DP - таблица, HDMI - расчёт) --- */
static bool combo_free_dpll(int port, int *id_out) {
    uint32_t dpc = mmio_read(0x164280u); /* DPCLKA_CFGCR0: поля DDI_CLK_SEL combo-портов */
    for (int id = 0; id < 2; id++) {
        bool used = false;
        for (int p = 0; p < 3; p++) {
            if (p == port)
                continue;
            uint32_t sel = (dpc >> ((uint32_t)(p & 3) * 2u)) & 3u;
            if (sel == (uint32_t)id)
                used = true;
            if (g_ver >= 12) {
                uint32_t cs = (mmio_read(0x46100u + (uint32_t)p * 4u) >> 28) & 0xFu;
                if (cs == (uint32_t)(id + 1))
                    used = true;
            }
        }
        if (!used) {
            *id_out = id;
            return true;
        }
    }
    return false;
}

static void icl_get_multipliers(int bestdiv, int *pdiv, int *qdiv, int *kdiv) {
    if (bestdiv % 2 == 0) {
        if (bestdiv == 2) { *pdiv = 2; *qdiv = 1; *kdiv = 1; }
        else if (bestdiv % 4 == 0) { *pdiv = 2; *qdiv = bestdiv / 4; *kdiv = 2; }
        else if (bestdiv % 6 == 0) { *pdiv = 3; *qdiv = bestdiv / 6; *kdiv = 2; }
        else if (bestdiv % 5 == 0) { *pdiv = 5; *qdiv = bestdiv / 10; *kdiv = 2; }
        else if (bestdiv % 14 == 0) { *pdiv = 7; *qdiv = bestdiv / 14; *kdiv = 2; }
    } else {
        if (bestdiv == 3 || bestdiv == 5 || bestdiv == 7) {
            *pdiv = bestdiv; *qdiv = 1; *kdiv = 1;
        } else { *pdiv = bestdiv / 3; *qdiv = 1; *kdiv = 3; }
    }
}

static bool icl_calculate_wrpll(uint32_t uport_khz, struct wrpll_params *out) {
    static const int dividers[] = {2,4,6,8,10,12,14,16,18,20,24,28,30,32,36,40,
                                   42,44,48,50,52,54,56,60,64,66,68,70,72,76,78,80,
                                   84,88,90,92,96,98,100,102,3,5,7,9,15,21};
    uint32_t afe = uport_khz * 5u;
    uint32_t dco_min = 7998000, dco_max = 10000000, dco_mid = (dco_min + dco_max) / 2;
    uint32_t best_dco = 0, best_cent = ~0u;
    int best_div = 0;
    for (unsigned i = 0; i < sizeof(dividers) / sizeof(dividers[0]); i++) {
        uint32_t dco = afe * (uint32_t)dividers[i];
        if (dco <= dco_max && dco >= dco_min) {
            uint32_t cent = dco > dco_mid ? dco - dco_mid : dco_mid - dco;
            if (cent < best_cent) {
                best_cent = cent;
                best_div = dividers[i];
                best_dco = dco;
            }
        }
    }
    if (!best_div)
        return false;
    int pdiv = 0, qdiv = 0, kdiv = 0;
    icl_get_multipliers(best_div, &pdiv, &qdiv, &kdiv);
    if (!pdiv || !qdiv || !kdiv)
        return false;
    out->kdiv_field = kdiv == 1 ? 1 : kdiv == 2 ? 2 : 4;
    out->pdiv_field = pdiv == 2 ? 1 : pdiv == 3 ? 2 : pdiv == 5 ? 4 : 8;
    out->qdiv_ratio = (uint32_t)qdiv;
    out->qdiv_mode = qdiv == 1 ? 0 : 1;
    uint64_t d = ((uint64_t)best_dco << 15) / 24000ull;
    out->dco_integer = (uint32_t)(d >> 15);
    out->dco_fraction = (uint32_t)(d & 0x7fff);
    out->central_field = 0;
    return true;
}

static bool combo_program(int port, uint32_t symbol_khz, bool is_dp) {
    /* upstream icl_dp_combo_pll_24MHz_values: поля уже регистровые значения */
    static const struct { uint32_t symbol, dco_int, dco_frac, pdiv, kdiv, qdiv, qmode; } tbl[] = {
        {540000, 0x151, 0x4000, 2, 1, 0, 0}, /* 5.4 */
        {270000, 0x151, 0x4000, 2, 2, 0, 0}, /* 2.7 */
        {162000, 0x151, 0x4000, 4, 2, 0, 0}, /* 1.62 */
        {324000, 0x151, 0x4000, 4, 1, 0, 0}, /* 3.24 */
        {216000, 0x168, 0x0000, 1, 2, 2, 1}, /* 2.16 */
        {432000, 0x168, 0x0000, 1, 2, 0, 0}, /* 4.32 */
        {648000, 0x195, 0x0000, 2, 1, 0, 0}, /* 6.48 */
        {810000, 0x151, 0x4000, 1, 1, 0, 0}, /* 8.1 */
    };
    int id;
    if (!combo_free_dpll(port, &id)) {
        kprintf(0, "[intel] порт %c: свободного combo DPLL нет\r\n", 'A' + port);
        return false;
    }
    struct wrpll_params pr;
    memset(&pr, 0, sizeof(pr));
    if (is_dp) {
        bool found = false;
        for (unsigned i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
            if (tbl[i].symbol == symbol_khz / 5) { /* таблица ключуется upstream port_clock */
                pr.dco_integer = tbl[i].dco_int;
                pr.dco_fraction = tbl[i].dco_frac;
                pr.pdiv_field = tbl[i].pdiv;
                pr.kdiv_field = tbl[i].kdiv;
                pr.qdiv_ratio = tbl[i].qdiv;
                pr.qdiv_mode = tbl[i].qmode;
                found = true;
                break;
            }
        }
        if (!found && !icl_calculate_wrpll(symbol_khz / 5, &pr)) {
            kprintf(0, "[intel] порт %c: combo DP для %u kHz не считается\r\n", 'A' + port, symbol_khz);
            return false;
        }
    } else if (!icl_calculate_wrpll(symbol_khz, &pr)) { /* HDMI: port_clock = пиксельклок */
        kprintf(0, "[intel] порт %c: combo PLL не считается для %u kHz\r\n", 'A' + port, symbol_khz);
        return false;
    }
    uint32_t cfg0 = (pr.dco_fraction << 10) | (pr.dco_integer & 0x3FFu);
    uint32_t cfg1 = (pr.qdiv_ratio << 10) | (pr.qdiv_mode << 9) |
                    (pr.kdiv_field << 6) | (pr.pdiv_field << 2) |
                    (g_ver >= 12 ? 0u : 3u); /* ICL: CENTRAL_FREQ_8400; TGL+: CFSELOVRD_NORMAL_XTAL */
    uint32_t base = g_ver >= 12 ? (id == 0 ? 0x164284u : 0x16428Cu)
                                : 0x164000u + (uint32_t)id * 0x80u;
    uint32_t enreg = 0x46010u + 4u * (uint32_t)id;
    rmw_bits(enreg, 0, 1u << 27);
    if (!poll_bit_set(enreg, 1u << 26, 300000)) {
        kprintf(0, "[intel] порт %c: combo DPLL%d power не поднялся\r\n", 'A' + port, id);
        return false;
    }
    mmio_write(base, cfg0);
    mmio_write(base + 4, cfg1);
    (void)mmio_read(base + 4);
    rmw_bits(enreg, 0, 1u << 31);
    if (!poll_bit_set(enreg, 1u << 30, 600000)) {
        kprintf(0, "[intel] порт %c: combo DPLL%d не залочился\r\n", 'A' + port, id);
        return false;
    }
    /* выбор PLL на порт - полями DPCLKA_CFGCR0 (отдельные RMW, как upstream) */
    rmw_bits(0x164280u, 3u << ((uint32_t)(port & 3) * 2u),
             (uint32_t)id << ((uint32_t)(port & 3) * 2u));
    clear_dpclka_off_combo(port);
    return true;
}

/* Запрограммировать PLL combo-порта и проверить чтением частоты */
static bool pll_program(int port, uint32_t symbol_khz, bool is_dp) {
    bool ok;
    if (g_ver == 8)
        ok = bdw_program(port, symbol_khz, is_dp);
    else if (g_ver <= 10)
        ok = skl_program(port, symbol_khz, is_dp);
    else if (g_ver == 11) {
        ok = combo_program(port, symbol_khz, is_dp);
    } else {
        ok = combo_program(port, symbol_khz, is_dp);
    }
    if (!ok)
        return false;
    uint32_t got = pll_link_mbps(port);
    uint32_t want_mbps = symbol_khz * 2u / 1000u;
    uint32_t diff = got > want_mbps ? got - want_mbps : want_mbps - got;
    return got && diff * 100 <= want_mbps;
}

/* --- HDMI: включение порта (без link training, TMDS) --- */
static bool hdmi_port_up(int port, int pipe) {
    uint64_t bufctl = 0x64000u + (uint32_t)port * 0x100u;
    uint32_t emp = (mmio_read(bufctl) >> 24) & 0xFu;
    kprintf(0, "[intel] HDMI порт %c: DDI_BUF_CTL trans select = %u (прошивка)\r\n",
            'A' + port, emp);
    rmw_bits(bufctl, 0, (1u << 31) | 1u); /* ENABLE | INIT_DISPLAY_DETECTED */
    trans_clock_sel(port, pipe);
    uint64_t tfc = 0x60400u + (uint32_t)pipe * 0x1000u;
    uint32_t v = mmio_read(tfc);
    if (g_ver >= 12) {
        v &= ~((0xFu << 27) | (7u << 24) | (7u << 20));
        v |= ((uint32_t)(port + 1)) << 27;
    } else {
        v &= ~((7u << 28) | (7u << 24) | (7u << 20));
        v |= ((uint32_t)port) << 28;
    }
    v |= (1u << 31); /* ENABLE; mode=HDMI(0), BPC=8, ширина - прошивочная */
    mmio_write(tfc, v);
    clear_dpclka_off_combo(port);
    return true;
}

/* --- общий коммит холодного выхода --- */
static bool cold_alloc_fb(const struct drm_mode_info *mode, uint8_t **virt_out,
                          uint64_t *phys_out, size_t *pages_out, uint32_t *pitch_out) {
    uint32_t pitch = (mode->width * 4u + 63u) & ~63u;
    uint64_t bytes = (uint64_t)pitch * mode->height;
    size_t pages = (size_t)((bytes + 4095) / 4096);
    size_t pow2 = 1;
    while (pow2 < pages)
        pow2 <<= 1;
    void *phys = pmm_alloc(pow2);
    if (!phys)
        return false;
    uint8_t *virt = (uint8_t *)((uint64_t)(uintptr_t)phys + pmm_get_hhdmoffset());
    memset(virt, 0, (size_t)bytes);
    *virt_out = virt;
    *phys_out = (uint64_t)(uintptr_t)phys;
    *pages_out = pow2;
    *pitch_out = pitch;
    return true;
}

static void cold_commit_output(const struct drm_mode_info *mode, uint8_t *virt,
                               uint64_t phys, size_t pages, uint32_t pitch) {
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
    g_fb_phys[1] = phys;
    g_fb_swaprb[1] = false;
    g_own_pages = pages;
    g_cold_mode = *mode;
    g_cold_mode_valid = true;
    g_second_own = true;
    g_nfb = 2;
}

/* DP-линк на заданной скорости: сначала все линии синка, при неудаче - 2 линии */
static bool cold_try_dp_link(int port, int pipe, uint32_t rate_mbps, int sink_lanes,
                             struct cold_mode *modes, int nm, int tc, const char *pname) {
    for (int attempt = 0; attempt < 2; attempt++) {
        int lanes = attempt == 0 ? sink_lanes : 2;
        if (attempt == 1 && lanes >= sink_lanes)
            break;
        if (lanes < 1)
            lanes = 1;
        if (lanes > 4)
            lanes = 4;
        int pick = -1;
        uint64_t cap = (uint64_t)rate_mbps * (uint64_t)lanes * 1000000ull * 95 / 100;
        for (int i = 0; i < nm; i++) {
            if ((uint64_t)modes[i].pc_khz * 1000ull * 24ull <= cap) {
                pick = i;
                break;
            }
        }
        if (pick < 0) {
            kprintf(0, "[intel] порт %s: ни один режим EDID не влезает в %u Mbps x%d - беру первый\r\n",
                    pname, rate_mbps, lanes);
            pick = 0;
        }
        struct drm_mode_info *mode = &modes[pick].m;
        uint8_t *virt;
        uint64_t phys;
        size_t pages;
        uint32_t pitch;
        if (!cold_alloc_fb(mode, &virt, &phys, &pages, &pitch)) {
            kprintf(0, "[intel] порт %s: pmm_alloc кадра %ux%u не удался\r\n", pname,
                    (unsigned)mode->width, (unsigned)mode->height);
            return false;
        }
        if (dp_port_up(port, pipe, rate_mbps, lanes, tc)) {
            cold_commit_output(mode, virt, phys, pages, pitch);
            kprintf(0, "[intel] второй выход поднят вручную: порт %s pipe B %ux%u линк %u Mbps x%d\r\n",
                    pname, (unsigned)mode->width, (unsigned)mode->height, rate_mbps, lanes);
            return true;
        }
        kprintf(0, "[intel] порт %s: обучение DP-линка (%u Mbps x%d) не удалось\r\n",
                pname, rate_mbps, lanes);
        pmm_free((void *)(uintptr_t)phys, pages);
    }
    return false;
}

/* Попробовать DP на combo-порте port */
static bool cold_try_dp(int port) {
    const int pipe = 1;
    char pname[8];
    uint8_t maxrate = 0, maxlane = 0;
    stbsp_snprintf(pname, sizeof(pname), "%c", 'A' + port);
    if (dpcd_read_tries(port, 0x001, &maxrate, 1, 2) != 0 ||
        dpcd_read_tries(port, 0x002, &maxlane, 1, 2) != 0) {
        kprintf(0, "[intel] порт %s: DP-синк по AUX не отвечает (DPCD недоступен)\r\n", pname);
        return false;
    }
    uint32_t sink_mbps = maxrate == 0x1E ? 8100 : maxrate == 0x14 ? 5400 :
                         maxrate == 0x0A ? 2700 : 1620;
    int lanes = maxlane & 0x1F;
    if (lanes > 4)
        lanes = 4;
    if (lanes < 1)
        lanes = 1;
    kprintf(0, "[intel] порт %s: DP-синк найден (макс %u Mbps, линий %d)\r\n",
            pname, sink_mbps, lanes);
    uint8_t edid[256];
    int nblocks = 0;
    if (!edid_read_aux(port, edid, sizeof(edid), &nblocks)) {
        kprintf(0, "[intel] порт %s: EDID по AUX не читается\r\n", pname);
        return false;
    }
    struct cold_mode modes[8];
    int nm = edid_modes(edid, nblocks, modes, 8);
    if (nm == 0) {
        kprintf(0, "[intel] порт %s: в EDID нет таймингов\r\n", pname);
        return false;
    }
    uint32_t pll = pll_link_mbps(port);
    if (!sink_supports(sink_mbps, pll)) {
        kprintf(0, "[intel] порт %s: частота PLL %u Mbps синку не подходит (макс %u) - пробую SPLL/программирование\r\n",
                pname, pll, sink_mbps);
        pll = try_spll(port, sink_mbps);
    }
    if (!pll || !sink_supports(sink_mbps, pll)) {
        static const uint32_t rates[4] = {8100, 5400, 2700, 1620};
        for (int ri = 0; ri < 4 && !pll; ri++)
            if (rates[ri] <= sink_mbps && pll_program(port, rates[ri] * 500, true))
                pll = rates[ri];
        if (pll)
            kprintf(0, "[intel] порт %s: PLL запрограммирован на %u Mbps\r\n", pname, pll);
    }
    if (!pll || !sink_supports(sink_mbps, pll)) {
        kprintf(0, "[intel] порт %s: подходящую частоту линка получить не удалось (PLL=%u), пропуск\r\n",
                pname, pll);
        return false;
    }
    return cold_try_dp_link(port, pipe, pll, lanes, modes, nm, -1, pname);
}

/* Попробовать HDMI на combo-порте port (EDID битбэнгом, TMDS) */
static bool cold_try_hdmi(int port) {
    const int pipe = 1;
    char pname[8];
    stbsp_snprintf(pname, sizeof(pname), "%c", 'A' + port);
    int gpio = hdmi_ddc_gpio(port);
    if (gpio < 0) {
        kprintf(0, "[intel] порт %s: DDC-пины HDMI для этого порта не известны (ver %d)\r\n", pname, g_ver);
        return false;
    }
    kprintf(0, "[intel] порт %s: пробую HDMI EDID (DDC GPIO %d)\r\n", pname, gpio);
    uint8_t edid[256];
    int nblocks = 0;
    if (!hdmi_edid_read(gpio, edid, sizeof(edid), &nblocks)) {
        kprintf(0, "[intel] порт %s: HDMI EDID по GPIO не читается\r\n", pname);
        return false;
    }
    struct cold_mode modes[8];
    int nm = edid_modes(edid, nblocks, modes, 8);
    if (nm == 0) {
        kprintf(0, "[intel] порт %s: в HDMI EDID нет таймингов\r\n", pname);
        return false;
    }
    int pick = -1;
    for (int i = 0; i < nm; i++)
        if (modes[i].pc_khz <= 340000) { /* TMDS без scrambling */
            pick = i;
            break;
        }
    if (pick < 0)
        pick = 0;
    struct drm_mode_info *mode = &modes[pick].m;
    uint32_t pc = modes[pick].pc_khz;
    kprintf(0, "[intel] порт %s: HDMI-монитор найден (%ux%u @ %u kHz)\r\n",
            pname, (unsigned)mode->width, (unsigned)mode->height, pc);
    uint32_t got = pll_link_mbps(port);
    uint32_t want = pc / 1000;
    uint32_t diff = got > want ? got - want : want - got;
    if (!(got && diff * 200 <= want) && !pll_program(port, pc, false)) {
        kprintf(0, "[intel] порт %s: PLL под TMDS %u kHz запрограммировать не удалось\r\n",
                pname, pc);
        return false;
    }
    uint8_t *virt;
    uint64_t phys;
    size_t pages;
    uint32_t pitch;
    if (!cold_alloc_fb(mode, &virt, &phys, &pages, &pitch)) {
        kprintf(0, "[intel] порт %s: pmm_alloc кадра %ux%u не удался\r\n", pname,
                (unsigned)mode->width, (unsigned)mode->height);
        return false;
    }
    if (!hdmi_port_up(port, pipe)) {
        pmm_free((void *)(uintptr_t)phys, pages);
        return false;
    }
    cold_commit_output(mode, virt, phys, pages, pitch);
    kprintf(0, "[intel] второй выход поднят вручную: порт %s pipe B HDMI %ux%u TMDS %u kHz\r\n",
            pname, (unsigned)mode->width, (unsigned)mode->height, pc);
    return true;
}

/* Попробовать USB-C DP alt-mode на TC-порте tc (0=TC1) */
static bool cold_try_tc(int tc) {
    const int pipe = 1;
    int port = tc + 3; /* PORT_TC1 = PORT_D = 3 */
    char pname[8];
    stbsp_snprintf(pname, sizeof(pname), "TC%d", tc + 1);
    wells_on(port); /* DDI + AUX wells (idx=port: TC1=3=порт D=AUX USBC1) */
    uint8_t maxrate = 0, maxlane = 0;
    if (dpcd_read_tries(port, 0x001, &maxrate, 1, 2) != 0 ||
        dpcd_read_tries(port, 0x002, &maxlane, 1, 2) != 0) {
        kprintf(0, "[intel] порт %s: DP-синк по AUX не отвечает (не DP alt-mode?)\r\n", pname);
        return false;
    }
    uint32_t sink_mbps = maxrate == 0x1E ? 8100 : maxrate == 0x14 ? 5400 :
                         maxrate == 0x0A ? 2700 : 1620;
    int lanes = maxlane & 0x1F;
    if (lanes > 4)
        lanes = 4;
    if (lanes < 1)
        lanes = 1;
    kprintf(0, "[intel] порт %s: DP-синк найден (макс %u Mbps, линий %d)\r\n",
            pname, sink_mbps, lanes);
    uint8_t edid[256];
    int nblocks = 0;
    if (!edid_read_aux(port, edid, sizeof(edid), &nblocks)) {
        kprintf(0, "[intel] порт %s: EDID по AUX не читается\r\n", pname);
        return false;
    }
    struct cold_mode modes[8];
    int nm = edid_modes(edid, nblocks, modes, 8);
    if (nm == 0) {
        kprintf(0, "[intel] порт %s: в EDID нет таймингов\r\n", pname);
        return false;
    }
    uint32_t pll = g_ver >= 12 ? dkl_mbps(tc) : mg_mbps(tc);
    uint32_t symbol = 0;
    if (sink_supports(sink_mbps, pll))
        symbol = pll * 500;
    if (!symbol) {
        static const uint32_t rates[4] = {8100, 5400, 2700, 1620};
        for (int ri = 0; ri < 4 && !symbol; ri++)
            if (rates[ri] <= sink_mbps && mg_program_tc(tc, rates[ri] * 500, true))
                symbol = rates[ri] * 500;
        if (symbol) {
            pll = symbol / 500;
            kprintf(0, "[intel] порт %s: MG/DKL PLL запрограммирован на %u Mbps\r\n", pname, pll);
        }
    }
    if (!symbol || !sink_supports(sink_mbps, pll)) {
        kprintf(0, "[intel] порт %s: MG/DKL частота недоступна (PLL=%u), пропуск\r\n", pname, pll);
        return false;
    }
    rmw_bits(0x46100u + (uint32_t)port * 4u, 0xFu << 28, 8u << 28); /* DDI_CLK_SEL = MG */
    return cold_try_dp_link(port, pipe, pll, lanes, modes, nm, tc, pname);
}

/* Порт уже задействован первым GOP-выходом (pipe A): холодно его трогать нельзя. */
static bool port_busy_by_gop(int port) {
    uint32_t v = mmio_read(0x60400u); /* TRANS_DDI_FUNC_CTL pipe A */
    if (v & (1u << 31)) {
        int p = g_ver >= 12 ? (int)((v >> 27) & 0xFu) - 1 : (int)((v >> 28) & 7u);
        if (p == port)
            return true;
    }
    return (mmio_read(0x64000u + (uint32_t)port * 0x100u) & (1u << 31)) != 0; /* DDI_BUF_CTL ENABLE */
}

/* Поднять второй выход: combo DP/HDMI на транскодере B, затем USB-C TC. */
static bool cold_second_output_search(void) {
    g_ddc_gen_now++; /* новый раунд: мёртвые DDC-пины пробуем снова */
    for (int port = 1; port <= 2; port++) {
        wells_on(port);
        if (cold_try_dp(port))
            return true;
        if (cold_try_hdmi(port))
            return true;
    }
    /* Порт A: на ряде ноутов это внешний HDMI (ASUS TUF F17 и т.п.), а не eDP.
       Пробуем только если порт не занят первым GOP-выходом. */
    if (port_busy_by_gop(0)) {
        kprintf(0, "[intel] порт A задействован первым GOP-выходом - холодная проба пропущена\r\n");
    } else {
        wells_on(0);
        if (cold_try_dp(0))
            return true;
        if (cold_try_hdmi(0))
            return true;
    }
    if (g_ver >= 11) {
        for (int tc = 0; tc < 4; tc++)
            if (cold_try_tc(tc))
                return true;
    }
    /* диагностика для лога, если так и не поднялось */
    for (int port = 0; port <= 2; port++) {
        int gpio = hdmi_ddc_gpio(port);
        if (gpio < 0 || (port == 0 && port_busy_by_gop(0)))
            continue;
        if (hdmi_edid_probe(gpio))
            kprintf(0, "[intel] порт %c: HDMI-монитор виден (EDID по GPIO есть), поднять не удалось\r\n", 'A' + port);
    }
    return false;
}

/* Обёртка с замером: поиск по мёртвым портам должен укладываться в секунды,
   а не в полминуты; время - в лог для контроля на железе. */
static bool cold_second_output(void) {
    uint32_t t0 = time_get_uptime_ms();
    bool ok = cold_second_output_search();
    kprintf(0, "[intel] холодный поиск второго выхода: %u мс (%s)\r\n",
            (unsigned)(time_get_uptime_ms() - t0),
            ok ? "поднят" : "не найден");
    return ok;
}


/* --- ACPI hotplug: Notify() о подключении монитора (uACPI) ---
   Монитор, воткнутый после загрузки, пробуем поднять отдельным потоком:
   сам notify-хендлер только ставит флаг (контекст uACPI не место для
   длинных MMIO-циклов). Фильтр: значение 0x80 (стандартный display
   hotplug) или имя узла дисплейного устройства. */
static volatile int g_acpi_display_hotplug;

static uacpi_status intel_acpi_notify(uacpi_handle ctx, uacpi_namespace_node *node,
                                      uacpi_u64 value) {
    (void)ctx;
    bool displayish = (value == 0x80);
    char nbuf[5];
    memcpy(nbuf, uacpi_namespace_node_name(node).text, 4);
    nbuf[4] = '\0';
    if (!displayish) {
        displayish = strncmp(nbuf, "VGA", 3) == 0 || strcmp(nbuf, "GFX0") == 0 ||
                     strcmp(nbuf, "GFX1") == 0 || strcmp(nbuf, "IGPU") == 0 ||
                     strcmp(nbuf, "DISP") == 0;
    }
    if (strcmp(nbuf, "PWRB") == 0 || strcmp(nbuf, "SLPB") == 0)
        return UACPI_STATUS_OK; /* кнопка питания/сна: не hotplug */
    if (displayish) {
        kprintf(0, "[intel] ACPI notify %s val=%llu - монитор подключён?\r\n",
                nbuf, (unsigned long long)value);
        g_acpi_display_hotplug = 1;
    }
    return UACPI_STATUS_OK;
}

static void intel_hotplug_thread(void *arg) {
    (void)arg;
    for (;;) {
        sched_sleep_ms(250);
        if (!g_acpi_display_hotplug)
            continue;
        g_acpi_display_hotplug = 0;
        if (g_second_own || g_nfb >= 2)
            continue; /* второй выход уже поднят */
        kprintf(0, "[intel] ACPI hotplug: пробую поднять второй выход\r\n");
        cold_second_output();
    }
}

static bool g_acpi_hotplug_started;

static void intel_acpi_hotplug_init(void) {
    if (g_acpi_hotplug_started)
        return;
    uacpi_namespace_node *root = uacpi_namespace_root();
    if (!root)
        return;
    uacpi_status st = uacpi_install_notify_handler(root, intel_acpi_notify, NULL);
    if (uacpi_unlikely_error(st)) {
        kprintf(0, "[intel] uACPI notify handler не встал: %u\r\n", (unsigned)st);
        return;
    }
    g_acpi_hotplug_started = true;
    sched_spawn(intel_hotplug_thread, NULL, 0);
    kprintf(0, "[intel] uACPI hotplug handler установлен (Notify -> второй выход)\r\n");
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
    intel_acpi_hotplug_init(); /* монитор могут воткнуть уже после загрузки */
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
