// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
// DisplayPort на картах с GSP. HDMI зажигается сразу, а DP надо сначала обучить:
// договориться с монитором о числе линий и скорости. Само обучение (шаблоны, уровни,
// проверка по AUX) делает GSP по одной команде DP_CTRL, как у nouveau для r535/r570;
// наше — прочитать возможности монитора, выбрать линии и скорость под режим, настроить
// поток (водяной знак, символы гашения) и выставить SOR с протоколом DP.
// Номера команд и раскладки параметров сверены с nouveau (nvkm/subdev/gsp/rm/r535 и
// r570, nvrm/disp.h), расчёт водяного знака — с dispnv50/disp.c (nv50_sor_dp_watermark_sst).
#include <drv/nvidia.h>
#include <scheduler/scheduler.h>
#include <string.h>

struct nvidia_dp_link {
    uint32_t lanes;
    uint32_t bw; // код скорости: 0x06 1,62, 0x0a 2,7, 0x14 5,4, 0x1e 8,1 Гбит/с
    bool enhanced_framing;
};

#define NV_DP_AUXCH_CTRL   0x731341u
#define NV_DP_CTRL         0x731343u
#define NV_DP_CONFIG_STREAM 0x731362u
#define NV_DP_SET_MANUAL   0x731365u
#define NV_AUXCH_SIZE      48u
#define NV_DP_CTRL_SIZE    28u
#define NV_STREAM_SIZE     84u
#define NV_MANUAL_SIZE     4u
#define NV_AUX_MAX         16u
// Команда AUX: тип (1 — родной AUX, 0 — I2C) бит 3, MOT бит 2, чтение 1, запись 0.
#define NV_AUX_NATIVE      (1u << 3)
#define NV_AUX_I2C_MOT     (1u << 2)
#define NV_AUX_READ        1u
#define NV_AUX_WRITE       0u
#define NV_EDID_I2C        0x50u
#define NV_DPCD_POWER      0x600u
#define NV_DPCD_CAPS       16u
// Биты DP_CTRL.cmd и поля data.
#define NV_CMD_SET_LANES   (1u << 0)
#define NV_CMD_SET_BW      (1u << 1)
#define NV_CMD_ENHANCED    (1u << 7)
#define NV_CMD_POST_LT_ADJ (1u << 10)
#define NV_CMD_TRAIN_REPEATER (1u << 13)
#define NV_OR_PROTOCOL_DP_B 9u
#define NV_DP_RETRIES      3
#define NV_REPLY_ACK       0u
#define NV_REPLY_DEFER     2u

static bool nv_dp_manual = false;

static uint32_t nv_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void nv_put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (i * 8));
}

// Один обмен AUX до 16 байт. false — GSP или монитор отказали.
static bool nv_dp_aux(const struct nvidia_card *card, uint32_t display_id,
                      uint32_t cmd, uint32_t addr, uint8_t *data, uint32_t n,
                      nvidia_log_fn log)
{
    for (int attempt = 0; attempt < NV_DP_RETRIES; ++attempt) {
        uint8_t p[NV_AUXCH_SIZE];
        memset(p, 0, sizeof(p));
        nv_put32(p + 4, display_id);
        p[8] = n == 0; // только адрес (конец транзакции I2C)
        nv_put32(p + 12, n ? cmd : (cmd & ~3u) | NV_AUX_WRITE);
        nv_put32(p + 16, addr);
        if (n && !(cmd & NV_AUX_READ))
            memcpy(p + 20, data, n);
        nv_put32(p + 36, n ? n - 1 : 0);
        uint32_t status = 0;
        if (nvidia_gsp_rm_control(card, NV_RM_CLIENT, NV_RM_DISP,
                                  NV_DP_AUXCH_CTRL, p, sizeof(p), &status,
                                  log))
            return false;
        uint32_t reply = nv_get32(p + 40), retry = nv_get32(p + 44);
        if (status && retry) {
            sched_sleep_ms((int)retry);
            continue;
        }
        if (status)
            return false;
        // Ответ монитора: 0 ACK, 1 NACK, 2 DEFER (занят, просит повторить).
        if (reply == NV_REPLY_DEFER) {
            sched_sleep_ms(1);
            continue;
        }
        if (reply != NV_REPLY_ACK)
            return false;
        if (n && (cmd & NV_AUX_READ))
            memcpy(data, p + 20, n);
        return true;
    }
    return false;
}

static bool nv_read_dpcd(const struct nvidia_card *card, uint32_t display_id,
                         uint32_t addr, uint8_t *out, uint32_t n,
                         nvidia_log_fn log)
{
    for (uint32_t done = 0; done < n;) {
        uint32_t k = n - done < NV_AUX_MAX ? n - done : NV_AUX_MAX;
        if (!nv_dp_aux(card, display_id, NV_AUX_NATIVE | NV_AUX_READ,
                       addr + done, out + done, k, log))
            return false;
        done += k;
    }
    return true;
}

// GSP по умолчанию сам решает, когда обучать DP. nouveau первым делом забирает это
// себе, иначе DP_CTRL от клиента не слушается.
static void nv_set_manual(const struct nvidia_card *card, nvidia_log_fn log)
{
    if (nv_dp_manual)
        return;
    uint8_t p[NV_MANUAL_SIZE];
    memset(p, 0, sizeof(p));
    uint32_t status = 0;
    if (!nvidia_gsp_rm_control(card, NV_RM_CLIENT, NV_RM_DISP, NV_DP_SET_MANUAL,
                               p, sizeof(p), &status, log))
        nvidia_gsp_log_value(log, "DP вручную, ответ", status);
    nv_dp_manual = true;
}

static uint32_t nv_rate_khz(uint32_t bw)
{
    return bw * 27000;
}

static bool nv_try_train(const struct nvidia_card *card, uint32_t display_id,
                         const uint8_t *dpcd, uint32_t lanes, uint32_t bw,
                         nvidia_log_fn log)
{
    uint32_t cmd = NV_CMD_SET_LANES | NV_CMD_SET_BW | NV_CMD_TRAIN_REPEATER;
    if (dpcd[2] & 0x80)
        cmd |= NV_CMD_ENHANCED;
    if ((dpcd[2] & 0x20) && !(dpcd[3] & 0x80))
        cmd |= NV_CMD_POST_LT_ADJ;
    uint32_t data = lanes | (bw << 8);
    for (int attempt = 0; attempt < NV_DP_RETRIES; ++attempt) {
        uint8_t p[NV_DP_CTRL_SIZE];
        memset(p, 0, sizeof(p));
        nv_put32(p + 4, display_id);
        nv_put32(p + 8, cmd);
        nv_put32(p + 12, data);
        uint32_t status = 0;
        if (nvidia_gsp_rm_control(card, NV_RM_CLIENT, NV_RM_DISP, NV_DP_CTRL,
                                  p, sizeof(p), &status, log))
            return false;
        uint32_t err = nv_get32(p + 16), retry = nv_get32(p + 20);
        nvidia_gsp_log_value(log, "DP обучение: линий", lanes);
        nvidia_gsp_log_value(log, "DP обучение: скорость", bw);
        nvidia_gsp_log_value(log, "DP обучение: ответ", status);
        nvidia_gsp_log_value(log, "DP обучение: ошибка", err);
        if (status && retry) {
            sched_sleep_ms((int)retry);
            continue;
        }
        return !status && !err;
    }
    return false;
}

struct nv_dp_symbols {
    uint32_t water_mark;
    uint32_t h_blank;
    uint32_t v_blank;
    bool ok;
};

// Перенос nv50_sor_dp_watermark_sst: 24 бита на точку, без DSC, TU 64.
static struct nv_dp_symbols nv_stream_symbols(
    const struct nvidia_display_timing *t, const struct nvidia_dp_link *link)
{
    const uint64_t PRECISION = 100000, TU = 64, DEPTH = 24, WM_ADJUST = 2,
                   WM_MIN = 20;
    struct nv_dp_symbols s;
    memset(&s, 0, sizeof(s));
    uint64_t pclk = t->hz, min_rate = (uint64_t)nv_rate_khz(link->bw) * 1000,
             lanes = link->lanes;
    uint64_t surface = t->width, raster = (uint64_t)t->width + t->h_blank;
    if (!pclk || !lanes || pclk * DEPTH >= 8 * min_rate * lanes)
        return s;
    uint64_t ratio = pclk * DEPTH * PRECISION / (8 * min_rate * lanes);
    if (ratio >= PRECISION)
        return s;
    uint64_t wm_f = ratio * TU * (PRECISION - ratio) / PRECISION;
    uint64_t wm = WM_ADJUST +
                  (2 * (DEPTH * PRECISION / (8 * lanes)) + wm_f) / PRECISION;
    uint64_t per_line = surface * DEPTH / (8 * lanes);
    if (wm > 39 || wm > per_line)
        return s;
    if (wm < WM_MIN)
        wm = WM_MIN;
    uint64_t bits = 3 * 8 * lanes + (link->enhanced_framing ? 3 * 8 * lanes : 0) +
                    3 * 8 * 4;
    uint64_t rem = surface % lanes;
    bits += rem ? (lanes - rem) * DEPTH : 0;
    uint64_t clocks = bits * PRECISION / (8 * lanes);
    uint64_t min_h_blank = clocks * pclk / min_rate / PRECISION + 12;
    if (min_h_blank > raster - surface || surface <= 60)
        return s;
    int64_t h = (int64_t)((raster - surface - min_h_blank) * min_rate / pclk) -
                1 - 3 - (lanes == 1 ? 9 : lanes == 2 ? 6 : 3);
    int64_t v = surface < 40
                    ? 0
                    : (int64_t)((surface - 40) * min_rate / pclk) - 1 -
                          (lanes == 1 ? 39 : lanes == 2 ? 21 : 12);
    s.water_mark = (uint32_t)wm;
    s.h_blank = h < 0 ? 0 : (uint32_t)h;
    s.v_blank = v < 0 ? 0 : (uint32_t)v;
    s.ok = true;
    return s;
}

void nvidia_dp_read_edid(const struct nvidia_card *card,
                         struct nvidia_gsp_output *o, nvidia_log_fn log)
{
    static uint8_t edid[256];
    uint8_t zero = 0;
    // Смещение 0 в EEPROM, дальше чтение по 16 байт с MOT, в конце транзакция без данных.
    if (!nv_dp_aux(card, o->display_id, NV_AUX_I2C_MOT | NV_AUX_WRITE,
                   NV_EDID_I2C, &zero, 1, log)) {
        nvidia_gsp_log_value(log, "DP EDID: монитор не ответил по AUX",
                             o->display_id);
        return;
    }
    uint32_t got = 0;
    for (; got < 128; got += NV_AUX_MAX)
        if (!nv_dp_aux(card, o->display_id, NV_AUX_I2C_MOT | NV_AUX_READ,
                       NV_EDID_I2C, edid + got, NV_AUX_MAX, log))
            break;
    nv_dp_aux(card, o->display_id, NV_AUX_READ, NV_EDID_I2C, NULL, 0, log);
    nvidia_gsp_log_value(log, "DP EDID: прочитано байт", got);
    if (got < 128)
        return;
    struct nvidia_edid_info e = nvidia_parse_edid(
        edid, got, o->max_hz ? o->max_hz : NVIDIA_MAX_TMDS_HZ);
    if (!e.valid) {
        nvidia_gsp_log_value(log, "DP EDID: не разобрался", 0);
        return;
    }
    o->edid_read = true;
    o->width = e.width;
    o->height = e.height;
    o->width_mm = e.width_mm;
    o->height_mm = e.height_mm;
    o->timing = e.timing;
    memcpy(o->name, e.name, sizeof(o->name));
}

uint32_t nvidia_dp_wake(const struct nvidia_card *card, uint32_t display_id,
                        nvidia_log_fn log)
{
    const int WAKE_TRIES = 10;
    const uint32_t WAKE_GAP_MS = 10, AFTER_D0_MS = 20;
    uint8_t dpcd[NV_DPCD_CAPS];
    memset(dpcd, 0, sizeof(dpcd));
    int tries = 0;
    bool ok = false;
    // Как drm_dp_dpcd_probe у Linux: спящий приёмник может промолчать на первые запросы.
    while (!ok && tries < WAKE_TRIES) {
        ok = nv_read_dpcd(card, display_id, 0, dpcd, sizeof(dpcd), log);
        ++tries;
        if (!ok)
            sched_sleep_ms((int)WAKE_GAP_MS);
    }
    nvidia_gsp_log_value(log, "DP DPCD, попыток", (uint64_t)tries);
    if (!ok)
        return 0;
    uint8_t d0 = 1;
    bool woke = nv_dp_aux(card, display_id, NV_AUX_NATIVE | NV_AUX_WRITE,
                          NV_DPCD_POWER, &d0, 1, log);
    nvidia_gsp_log_value(log, woke ? "DP монитор разбужен (D0)" : "DP D0 не принят",
                         display_id);
    sched_sleep_ms((int)AFTER_D0_MS);
    uint32_t lanes = dpcd[2] & 0x1F, bw = dpcd[1];
    if (lanes != 1 && lanes != 2 && lanes != 4)
        lanes = 4;
    if (bw > 0x1E)
        bw = 0x1E;
    nvidia_gsp_log_value(log, "DP DPCD версия", dpcd[0]);
    nvidia_gsp_log_value(log, "DP линий", lanes);
    nvidia_gsp_log_value(log, "DP скорость", bw);
    return nvidia_dp_max_pixel_hz(lanes, bw);
}

const char *nvidia_dp_train(const struct nvidia_card *card, uint32_t display_id,
                            const struct nvidia_display_timing *timing,
                            struct nvidia_dp_link *link, nvidia_log_fn log)
{
    nv_set_manual(card, log);
    uint8_t dpcd[NV_DPCD_CAPS];
    memset(dpcd, 0, sizeof(dpcd));
    if (!nv_read_dpcd(card, display_id, 0, dpcd, sizeof(dpcd), log))
        return "DPCD монитора не читается";
    nvidia_gsp_log_value(log, "DPCD версия", dpcd[0]);
    nvidia_gsp_log_value(log, "DPCD скорость", dpcd[1]);
    nvidia_gsp_log_value(log, "DPCD линий", dpcd[2] & 0x1F);
    // Монитор мог спать: D0 (nouveau делает так же).
    uint8_t d0 = 1;
    nv_dp_aux(card, display_id, NV_AUX_NATIVE | NV_AUX_WRITE, NV_DPCD_POWER, &d0,
              1, log);
    uint32_t max_lanes = dpcd[2] & 0x1F, max_bw = dpcd[1];
    if (max_lanes != 1 && max_lanes != 2 && max_lanes != 4)
        max_lanes = 4;
    if (max_bw > 0x1E)
        max_bw = 0x1E;
    static const uint32_t RATES[] = {0x06, 0x0A, 0x14, 0x1E};
    uint64_t need_khz = (uint64_t)timing->hz / 1000 * 24 / 8;
    // Как nouveau: больше линий, меньше скорость. Сначала то, чего хватает режиму.
    for (uint32_t lanes = max_lanes; lanes; lanes >>= 1) {
        for (uint32_t i = 0; i < sizeof(RATES) / sizeof(RATES[0]); ++i) {
            uint32_t bw = RATES[i];
            if (bw > max_bw || (uint64_t)nv_rate_khz(bw) * lanes < need_khz)
                continue;
            if (nv_try_train(card, display_id, dpcd, lanes, bw, log)) {
                link->lanes = lanes;
                link->bw = bw;
                link->enhanced_framing = (dpcd[2] & 0x80) != 0;
                return NULL;
            }
        }
    }
    return "DP не обучился ни на одной скорости";
}

const char *nvidia_dp_config_stream(const struct nvidia_card *card,
                                    uint32_t head, uint32_t sor,
                                    uint32_t protocol,
                                    const struct nvidia_display_timing *timing,
                                    const struct nvidia_dp_link *link,
                                    nvidia_log_fn log)
{
    struct nv_dp_symbols s = nv_stream_symbols(timing, link);
    if (!s.ok)
        return "режим не влезает в линию DP";
    nvidia_gsp_log_value(log, "DP водяной знак", s.water_mark);
    nvidia_gsp_log_value(log, "DP символов hblank", s.h_blank);
    nvidia_gsp_log_value(log, "DP символов vblank", s.v_blank);
    uint8_t p[NV_STREAM_SIZE];
    memset(p, 0, sizeof(p));
    nv_put32(p + 4, head);
    nv_put32(p + 8, sor);
    nv_put32(p + 12, protocol == NV_OR_PROTOCOL_DP_B ? 1 : 0);
    p[16] = 1; // bEnableOverride
    nv_put32(p + 24, s.h_blank);
    nv_put32(p + 28, s.v_blank);
    p[68] = link->enhanced_framing ? 1 : 0;
    nv_put32(p + 72, 64); // tuSize
    nv_put32(p + 76, s.water_mark);
    uint32_t status = 0;
    const char *err = nvidia_gsp_rm_control(card, NV_RM_CLIENT, NV_RM_DISP,
                                            NV_DP_CONFIG_STREAM, p, sizeof(p),
                                            &status, log);
    if (err)
        return err;
    nvidia_gsp_log_value(log, "DP поток, ответ", status);
    return status ? "GSP не принял поток DP" : NULL;
}

// Сон монитора: D3 в DPCD 0x600. Перед сном запоминаю линию (0x100 скорость,
// 0x101 линии), после пробуждения смотрю статус линий и, если монитор её потерял,
// обучаю заново на тех же параметрах, как nouveau при возврате из DPMS.
#define NV_DPCD_LINK_BW     0x100u
#define NV_DPCD_LANE_STATUS 0x202u
#define NV_POWER_D0         1u
#define NV_POWER_D3         2u
#define NV_LANE_OK          0x7u // CR_DONE, EQ_DONE, SYMBOL_LOCKED

struct nv_dp_slept {
    uint32_t display_id;
    uint8_t bw, lanes;
};

static struct nv_dp_slept nv_dp_slept[NVIDIA_GSP_MAX_OUTPUTS];
static int nv_dp_nslept = 0;

static bool nv_link_ok(const struct nvidia_card *card, uint32_t display_id,
                       uint32_t lanes, nvidia_log_fn log)
{
    uint8_t st[3];
    memset(st, 0, sizeof(st));
    if (!nv_read_dpcd(card, display_id, NV_DPCD_LANE_STATUS, st, sizeof(st),
                      log))
        return false;
    for (uint32_t l = 0; l < lanes && l < 4; ++l)
        if (((st[l / 2] >> ((l & 1) * 4)) & NV_LANE_OK) != NV_LANE_OK)
            return false;
    return lanes < 2 || (st[2] & 1);
}

int nvidia_dp_sleep_monitors(const struct nvidia_card *card,
                             const uint32_t *ids, int n, nvidia_log_fn log)
{
    nv_dp_nslept = 0;
    for (int i = 0; i < n && nv_dp_nslept < NVIDIA_GSP_MAX_OUTPUTS; ++i) {
        uint8_t cfg[2];
        memset(cfg, 0, sizeof(cfg));
        if (!nv_read_dpcd(card, ids[i], NV_DPCD_LINK_BW, cfg, sizeof(cfg), log))
            continue;
        uint8_t d3 = NV_POWER_D3;
        if (!nv_dp_aux(card, ids[i], NV_AUX_NATIVE | NV_AUX_WRITE, NV_DPCD_POWER,
                       &d3, 1, log))
            continue;
        nv_dp_slept[nv_dp_nslept].display_id = ids[i];
        nv_dp_slept[nv_dp_nslept].bw = cfg[0];
        nv_dp_slept[nv_dp_nslept].lanes = (uint8_t)(cfg[1] & 0x1F);
        ++nv_dp_nslept;
        nvidia_gsp_log_value(log, "DP монитор уснул (D3)", ids[i]);
    }
    return nv_dp_nslept;
}

int nvidia_dp_wake_slept(const struct nvidia_card *card, nvidia_log_fn log)
{
    const int WAKE_TRIES = 10;
    const uint32_t WAKE_GAP_MS = 10, SETTLE_MS = 60;
    int woke = 0;
    for (int i = 0; i < nv_dp_nslept; ++i) {
        struct nv_dp_slept *s = &nv_dp_slept[i];
        uint8_t d0 = NV_POWER_D0;
        bool ok = false;
        for (int t = 0; t < WAKE_TRIES && !ok; ++t) {
            ok = nv_dp_aux(card, s->display_id, NV_AUX_NATIVE | NV_AUX_WRITE,
                           NV_DPCD_POWER, &d0, 1, log);
            if (!ok)
                sched_sleep_ms((int)WAKE_GAP_MS);
        }
        if (!ok) {
            nvidia_gsp_log_value(log, "DP монитор не проснулся", s->display_id);
            continue;
        }
        sched_sleep_ms((int)SETTLE_MS);
        uint32_t lanes =
            (s->lanes == 1 || s->lanes == 2 || s->lanes == 4) ? s->lanes : 4;
        if (!nv_link_ok(card, s->display_id, lanes, log)) {
            uint8_t dpcd[NV_DPCD_CAPS];
            memset(dpcd, 0, sizeof(dpcd));
            nv_read_dpcd(card, s->display_id, 0, dpcd, sizeof(dpcd), log);
            nv_set_manual(card, log);
            bool trained = s->bw && nv_try_train(card, s->display_id, dpcd,
                                                 lanes, s->bw, log);
            nvidia_gsp_log_value(log,
                                 trained ? "DP линия обучена заново"
                                         : "DP линию обучить не вышло",
                                 s->display_id);
        }
        ++woke;
    }
    nv_dp_nslept = 0;
    return woke;
}

// Яркость по DDC/CI: I2C поверх AUX, адрес 0x37, команда Set VCP 0x10 (яркость).
bool nvidia_dp_ddc_brightness(const struct nvidia_card *card,
                              uint32_t display_id, int percent,
                              nvidia_log_fn log)
{
    const uint32_t DDC_CI = 0x37;
    const uint8_t HOST = 0x51, LEN_SET = 0x84, OP_SET_VCP = 0x03,
                  VCP_BRIGHTNESS = 0x10, DEST = 0x6E;
    uint8_t v = (uint8_t)(percent < 0 ? 0 : percent > 100 ? 100 : percent);
    uint8_t m[7] = {HOST, LEN_SET, OP_SET_VCP, VCP_BRIGHTNESS, 0, v, 0};
    uint8_t chk = DEST;
    for (int i = 0; i < 6; ++i)
        chk ^= m[i];
    m[6] = chk;
    bool ok = nv_dp_aux(card, display_id, NV_AUX_I2C_MOT | NV_AUX_WRITE, DDC_CI,
                        m, sizeof(m), log);
    nv_dp_aux(card, display_id, NV_AUX_WRITE, DDC_CI, NULL, 0, log);
    return ok;
}
