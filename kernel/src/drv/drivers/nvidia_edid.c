// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
#include <drv/nvidia.h>
#include <string.h>

// Описание режима EDID: 18 байт. Нули в первых двух байтах значат «не режим».
struct nvidia_display_timing nvidia_parse_edid_timing(const uint8_t *b)
{
    const uint32_t HZ_UNIT = 10000, DIGITAL_SEPARATE = 3;
    struct nvidia_display_timing t;
    memset(&t, 0, sizeof(t));
    uint32_t clock = b[0] | ((uint32_t)b[1] << 8);
    if (!clock)
        return t;
    t.hz = clock * HZ_UNIT;
    t.width = b[2] | ((uint32_t)(b[4] & 0xF0) << 4);
    t.h_blank = b[3] | ((uint32_t)(b[4] & 0x0F) << 8);
    t.height = b[5] | ((uint32_t)(b[7] & 0xF0) << 4);
    t.v_blank = b[6] | ((uint32_t)(b[7] & 0x0F) << 8);
    t.h_front = b[8] | ((uint32_t)(b[11] & 0xC0) << 2);
    t.h_sync = b[9] | ((uint32_t)(b[11] & 0x30) << 4);
    t.v_front = (b[10] >> 4) | ((uint32_t)(b[11] & 0x0C) << 2);
    t.v_sync = (b[10] & 0x0F) | ((uint32_t)(b[11] & 0x03) << 4);
    if (((b[17] >> 3) & 3) == DIGITAL_SEPARATE) {
        t.vsync_negative = !(b[17] & 4);
        t.hsync_negative = !(b[17] & 2);
    }
    t.valid = t.width && t.height && t.h_blank > t.h_front &&
              t.v_blank > t.v_front;
    return t;
}

// Если монитор предлагает только режимы быстрее HDMI 1.4, считаю сокращённую
// развёртку CVT на 60 Гц: 2560x1440 укладывается в 242 МГц.
struct nvidia_display_timing nvidia_reduced_timing60(uint32_t width,
                                                     uint32_t height)
{
    const uint32_t H_BLANK = 160, H_FRONT = 48, H_SYNC = 32, V_FRONT = 3,
                   V_SYNC = 5, HZ = 60;
    const uint32_t MIN_BLANK_PER_MILLE = 972;
    struct nvidia_display_timing t;
    memset(&t, 0, sizeof(t));
    uint32_t total =
        (height * 1000 + MIN_BLANK_PER_MILLE - 1) / MIN_BLANK_PER_MILLE;
    t.width = width;
    t.height = height;
    t.h_blank = H_BLANK;
    t.h_front = H_FRONT;
    t.h_sync = H_SYNC;
    t.v_blank = total - height;
    t.v_front = V_FRONT;
    t.v_sync = V_SYNC;
    t.vsync_negative = true;
    t.hz = (width + H_BLANK) * total * HZ;
    t.valid = width && height && t.v_blank > V_FRONT;
    return t;
}

// Сколько точек в секунду пропускает линия DP при 24 битах на точку. bw — код
// скорости DPCD (0x06, 0x0a, 0x14, 0x1e): после 8b/10b каждая линия несёт bw*27 МБ/с.
uint32_t nvidia_dp_max_pixel_hz(uint32_t lanes, uint32_t bw)
{
    const uint64_t BYTES_PER_UNIT = 27000000, BYTES_PER_PIXEL = 3;
    return (uint32_t)((uint64_t)lanes * bw * BYTES_PER_UNIT / BYTES_PER_PIXEL);
}

// Самый быстрый режим базового блока, который пролезет в max_hz. По умолчанию это
// TMDS без скремблирования (HDMI 1.4); у DP предел даёт линия, см. выше.
struct nvidia_display_timing nvidia_pick_timing(const uint8_t *edid,
                                                uint32_t max_hz)
{
    const uint32_t FIRST = 54, SIZE = 18, COUNT = 4;
    struct nvidia_display_timing best, top;
    memset(&best, 0, sizeof(best));
    memset(&top, 0, sizeof(top));
    for (uint32_t k = 0; k < COUNT; ++k) {
        struct nvidia_display_timing t =
            nvidia_parse_edid_timing(edid + FIRST + k * SIZE);
        if (!t.valid)
            continue;
        if (!top.valid)
            top = t;
        if (t.hz <= max_hz && t.hz > best.hz)
            best = t;
    }
    if (best.valid || !top.valid)
        return best;
    struct nvidia_display_timing reduced =
        nvidia_reduced_timing60(top.width, top.height);
    if (reduced.hz <= max_hz)
        return reduced;
    memset(&best, 0, sizeof(best));
    return best;
}

// Почему выход не годится во второй монитор, NULL — годится.
const char *nvidia_dark_problem(bool connected, int head, bool edid_read,
                                bool timing_valid)
{
    if (!connected)
        return "не подключён";
    if (head >= 0)
        return "уже светится (головка занята)";
    if (!edid_read)
        return "EDID не прочитан, монитор не ответил";
    if (!timing_valid)
        return "в EDID нет режима, который пролезет в выход";
    return NULL;
}

// Беру базовый блок: имя монитора из дескриптора 0xFC и родной режим из первого.
struct nvidia_edid_info nvidia_parse_edid(const uint8_t *d, uint32_t size,
                                          uint32_t max_hz)
{
    const uint32_t BLOCK = 128, FIRST_DESCRIPTOR = 54, DESCRIPTOR = 18,
                   COUNT = 4, NAME_TAG = 0xFC, TEXT = 5, TEXT_SIZE = 13;
    static const uint8_t MAGIC[] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
    struct nvidia_edid_info e;
    memset(&e, 0, sizeof(e));
    if (size < BLOCK)
        return e;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < BLOCK; ++i)
        sum = (uint8_t)(sum + d[i]);
    if (sum)
        return e;
    for (uint32_t i = 0; i < sizeof(MAGIC); ++i)
        if (d[i] != MAGIC[i])
            return e;
    e.valid = true;
    e.timing = nvidia_pick_timing(d, max_hz);
    for (uint32_t k = 0; k < COUNT; ++k) {
        const uint8_t *b = d + FIRST_DESCRIPTOR + k * DESCRIPTOR;
        if (b[0] || b[1]) {
            if (!e.width) {
                e.width = b[2] | ((uint32_t)(b[4] & 0xF0) << 4);
                e.height = b[5] | ((uint32_t)(b[7] & 0xF0) << 4);
                e.width_mm = b[12] | ((uint32_t)(b[14] & 0xF0) << 4);
                e.height_mm = b[13] | ((uint32_t)(b[14] & 0x0F) << 8);
            }
            continue;
        }
        if (b[3] != NAME_TAG)
            continue;
        uint32_t n = 0;
        while (n < TEXT_SIZE && b[TEXT + n] >= 0x20 && b[TEXT + n] < 0x7F) {
            e.name[n] = (char)b[TEXT + n];
            ++n;
        }
        while (n && e.name[n - 1] == ' ')
            e.name[--n] = 0;
    }
    return e;
}
