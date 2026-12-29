// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
// Второй монитор. Каналы дисплея создаёт GSP, а методы в них пишем мы. Супервизор
// дисплея работает внутри GSP, поэтому здесь его нет. Главная тонкость: с появлением
// core-канала мы отвечаем за все головки, поэтому головке с рабочим столом отдаём её
// собственные значения, снятые с регистров, и картинка на ней не должна дрогнуть.
// Команды дисплея, тайминги и LUT — разметка классов c77d/c67e из заголовков nouveau.
#include <drv/nvidia.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <scheduler/scheduler.h>
#include <string.h>
#include <klog.h>

struct nvidia_dp_link {
    uint32_t lanes;
    uint32_t bw;
    bool enhanced_framing;
};

const char *nvidia_dp_train(const struct nvidia_card *card, uint32_t display_id,
                            const struct nvidia_display_timing *timing,
                            struct nvidia_dp_link *link, nvidia_log_fn log);
const char *nvidia_dp_config_stream(const struct nvidia_card *card,
                                    uint32_t head, uint32_t sor,
                                    uint32_t protocol,
                                    const struct nvidia_display_timing *timing,
                                    const struct nvidia_dp_link *link,
                                    nvidia_log_fn log);

#define NV_DISP_ROOT_CLASS  0xC770u
#define NV_DISP_CORE_CLASS  0xC77Du
#define NV_DISP_WNDW_CLASS  0xC67Eu
#define NV_CTX_SYNC         0xF0000000u
#define NV_CTX_VRAM         0xF0000001u
#define NV_CTX_FB           0xFB000000u
#define NV_PIXEL_A8R8G8B8   0xCFu
#define NV_LUT_ENTRIES      1024u
#define NV_LUT_HEADER       0x20u
#define NV_LUT_ENTRY        8u
#define NV_LUT_BYTES        (NV_LUT_HEADER + (NV_LUT_ENTRIES + 1) * NV_LUT_ENTRY)
#define NV_RAMHT_BYTES      0x2000u
#define NV_RAMHT_BITS       10u
#define NV_DISP_OBJECT_SIZE 0x20u
#define NV_DISP_MAX_OBJECTS 32u
#define NV_DISP_IMAGE_BYTES (NV_RAMHT_BYTES + NV_DISP_MAX_OBJECTS * NV_DISP_OBJECT_SIZE)
#define NV_CTXDMA_FLAGS_SYNC 0x45u
#define NV_CTXDMA_FLAGS_FB   0x45u

// Первый гигабайт занят кадром прошивки и попадает в большие страницы загрузчика.
#define NV_VRAM_DISP        0x40000000ull
#define NV_VRAM_SYNC        (NV_VRAM_DISP + 0x10000)
#define NV_VRAM_OLUT        (NV_VRAM_DISP + 0x20000)
#define NV_VRAM_ILUT        (NV_VRAM_DISP + 0x24000)
#define NV_VRAM_SECOND      (NV_VRAM_DISP + 0x1000000)
// Второму кадру хватит 64 МиБ даже на 4K. Дальше родной кадр основного монитора.
#define NV_VRAM_FIRST       (NV_VRAM_DISP + 0x5000000)
// Запасные кадры для переворота, за ними картинки курсора и кадры плоскостей с видео.
#define NV_FRAME_BYTES      0x4000000ull
#define NV_VRAM_FIRST_SPARE (NV_VRAM_FIRST + NV_FRAME_BYTES)
#define NV_VRAM_SECOND_SPARE (NV_VRAM_FIRST_SPARE + NV_FRAME_BYTES)
#define NV_VRAM_CURSOR      (NV_VRAM_SECOND_SPARE + NV_FRAME_BYTES)
#define NV_CURSOR_STEP_V    0x40000ull
#define NV_VRAM_PLANE       (NV_VRAM_CURSOR + 0x100000)
#define NV_HEADS            2
#define NV_CURSOR_SIDE      128
#define NV_NOTIFY_FLIP_BASE 0x100u
#define NV_NOTIFY_PLANE_BASE 0x300u
#define NV_NOTIFY_STEP      0x100u
#define NV_CURSOR_CLASS     0xC67Au
#define NV_USER_CURSOR      0x6D8000u
#define NV_WIMM_CLASS       0xC67Bu
#define NV_USER_WIMM        0x6B0000u
#define NV_PIO_FREE         0x08u
#define NV_PIO_UPDATE       0x200u
#define NV_PIO_POINT        0x208u
#define NV_CURSOR_ALLOC_SIZE 16u
#define NV_JUMP_TO_START    0x20000000u
#define NV_DISP_MEMORY_SIZE 0x10000ull
#define NV_CTXDMA_SYNC_SIZE 0x1000ull
#define NV_ADDR_FBMEM       2u
#define NV_ADDR_SYSMEM      1u
#define NV_WRITECOMBINED    2u
#define NV_PHYS_COHERENT    3u
#define NV_CACHE_SNOOP      1u
#define NV_INTERNAL_WRITE_INST_MEM 0x20800A49u
#define NV_INTERNAL_PUSHBUFFER     0x20800A58u
#define NV_WRITE_INST_SIZE  24u
#define NV_PUSHBUFFER_SIZE  56u
#define NV_CHANNEL_PARAMS_SIZE 40u
#define NV_DISP_ASSIGN_SOR  0x731152u
#define NV_ASSIGN_SOR_SIZE  80u
#define NV_ASSIGN_SOR_LIST  40u
#define NV_ASSIGN_SOR_ENTRY 8u
#define NV_DISP_HDMI_ENABLE 0x730273u
#define NV_HDMI_ENABLE_SIZE 12u
#define NV_MAX_SORS         4u
#define NV_SOR_ARM          0x688300u
#define NV_SOR_STEP         0x20u
#define NV_SOR_OWNER_MASK   0xFFu
#define NV_HEAD_VIEW_OUT    0x58u
#define NV_HEAD_ARM         0x68A000u
#define NV_HEAD_ACTIVE      0u
#define NV_HEAD_SECOND      1u
#define NV_WINDOW_FIRST     0u
#define NV_WINDOW_SECOND    2u
#define NV_WINDOW_MASK      ((1u << NV_WINDOW_FIRST) | (1u << NV_WINDOW_SECOND))
#define NV_CHID_CORE        0u
#define NV_CHID_WINDOW      1u
#define NV_USER_CORE        0x680000u
#define NV_USER_WINDOW      0x690000u
#define NV_USER_STEP        0x1000u
#define NV_USER_GET         4u
#define NV_RM_DISP_ROOT     (NV_DISP_ROOT_CLASS << 16)
#define NV_PUSH_WORDS       1024u
#define NV_PUSH_BYTES       4096u
#define NV_NOTIFY_FINISHED  2u
#define NV_NOTIFY_SHIFT     30u
#define NV_NOTIFY_MS        3000
#define NV_GET_MS           2000

struct nv_head_setup {
    uint32_t head, display_id;
    uint32_t raster_size, sync_end, blank_end, blank_start, blank2, interlace;
    uint32_t hz, hz_max, resource, view_in, view_out, procamp, dither;
    uint64_t olut;
};

struct nv_window_setup {
    uint32_t window_mask, width, height, pitch, out_width, out_height;
    uint64_t offset, ilut;
    uint32_t depth; // чем меньше, тем ближе к зрителю
    uint32_t pixel_width;  // источник, если он не равен размеру на экране
    uint32_t pixel_height;
};

struct nv_disp_push {
    uint32_t *data;
    uint32_t cap, count;
    bool overflow;
};

struct nv_channel {
    uint32_t oclass, instance, user;
    uint64_t phys;
    uint32_t *words;
    struct nv_disp_push push;
    uint32_t put;
};

struct nv_plane {
    struct nv_channel window, imm;
    volatile uint8_t *frames[2];
    bool open, failed, shown, pending;
    int buffer, x, y;
};

static struct {
    bool memory_ready, root_ready, lit, tried;
    bool cold; /* lit через холодный запуск: головка 0 не светилась */
    struct nv_channel core, first, second;
    struct nvidia_card card;
    volatile uint8_t *sync;
    bool cursor_on, cursor_failed;
    volatile uint8_t *cursor_image[NV_HEADS];
    /* Экраны для внешних потребителей (WM/present): кадры в VRAM. */
    volatile uint8_t *second_mem;
    uint32_t second_w, second_h;
    volatile uint8_t *first_mem;
    uint32_t first_w, first_h;
    uint32_t active_display_id; /* из GSP-опроса: ARM-регистр отдаёт 0 */
} nv_d;

static struct nv_plane nv_g_plane[NV_HEADS] = {{.x = -1, .y = -1},
                                                {.x = -1, .y = -1}};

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

static void nv_put64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        p[i] = (uint8_t)(v >> (i * 8));
}

static void nv_log_line(nvidia_log_fn log, const char *s)
{
    if (log)
        log(s);
}

static volatile uint8_t *nv_vram_map(const struct nvidia_card *card,
                                     uint64_t offset, uint64_t size)
{
    return (volatile uint8_t *)nvidia_vram_map(card, offset, size, false);
}

static void nv_vram_copy(volatile uint8_t *to, const void *from, uint32_t bytes)
{
    const uint32_t *s = (const uint32_t *)from;
    volatile uint32_t *t = (volatile uint32_t *)(void *)to;
    for (uint32_t i = 0; i < bytes / 4; ++i)
        t[i] = s[i];
}

// Копирование картинки в память карты: dst_pitch в байтах, src_stride в точках.
static void nv_copy_to_card(volatile uint8_t *dst, const uint32_t *src,
                            uint32_t w, uint32_t h, uint32_t dst_pitch,
                            uint32_t src_stride)
{
    volatile uint32_t *d32 = (volatile uint32_t *)(void *)dst;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            d32[y * (dst_pitch / 4) + x] = src[y * src_stride + x];
}

static uint32_t nv_pack_pair(uint32_t x, uint32_t y)
{
    return (x & 0xFFFF) | (y << 16);
}

// Железо считает строку от начала синхроимпульса, поэтому всё со сдвигом и минус один.
static struct nv_head_setup nv_head_from_timing(
    uint32_t head, uint32_t display_id, const struct nvidia_display_timing *t)
{
    const uint32_t DEPTH_24 = 4u << 4, HSYNC_NEGATIVE = 1u << 2,
                   VSYNC_NEGATIVE = 1u << 3, NO_PACKET_WINDOW = 0x3Fu << 26;
    struct nv_head_setup h;
    memset(&h, 0, sizeof(h));
    h.head = head;
    h.display_id = display_id;
    h.blank2 = 1;
    uint32_t h_blank_end = t->h_blank - t->h_front - 1,
             v_blank_end = t->v_blank - t->v_front - 1;
    h.raster_size = nv_pack_pair(t->width + t->h_blank,
                                 t->height + t->v_blank);
    h.sync_end = nv_pack_pair(t->h_sync - 1, t->v_sync - 1);
    h.blank_end = nv_pack_pair(h_blank_end, v_blank_end);
    h.blank_start = nv_pack_pair(h_blank_end + t->width,
                                 v_blank_end + t->height);
    h.hz = h.hz_max = t->hz;
    h.resource = DEPTH_24 | NO_PACKET_WINDOW |
                 (t->hsync_negative ? HSYNC_NEGATIVE : 0) |
                 (t->vsync_negative ? VSYNC_NEGATIVE : 0);
    h.view_in = h.view_out = nv_pack_pair(t->width, t->height);
    return h;
}

// Владелец в младших битах, протокол с бита 8. Линк выбирает разводка платы.
static uint32_t nv_sor_control_for(uint32_t head, uint32_t protocol)
{
    const uint32_t SINGLE_TMDS_A = 1, SINGLE_TMDS_B = 2, PROTOCOL_SHIFT = 8;
    const uint32_t TMDS_B = 2, DP_A = 8, DP_B = 9;
    uint32_t link = protocol == DP_A || protocol == DP_B
                        ? protocol
                        : protocol == TMDS_B ? SINGLE_TMDS_B : SINGLE_TMDS_A;
    return (1u << head) | (link << PROTOCOL_SHIFT);
}

// Заголовок метода: число слов с бита 18 и смещение метода как есть.
static void nv_push_method(struct nv_disp_push *p, uint32_t method,
                           uint32_t value)
{
    if (p->count + 2 > p->cap) {
        p->overflow = true;
        return;
    }
    p->data[p->count++] = (1u << 18) | method;
    p->data[p->count++] = value;
}

static void nv_push_core_init(struct nv_disp_push *p)
{
    const uint32_t WINDOWS = 8, STEP = 0x80, FORMATS = 0xF;
    const uint32_t USAGE = 0x7FFF | (1u << 16) | (1u << 20);
    nv_push_method(p, 0x208, NV_CTX_SYNC);
    for (uint32_t w = 0; w < WINDOWS; ++w) {
        nv_push_method(p, 0x1004 + w * STEP, FORMATS);
        nv_push_method(p, 0x1008 + w * STEP, 0);
        nv_push_method(p, 0x1010 + w * STEP, USAGE);
    }
}

static void nv_push_window_owners(struct nv_disp_push *p)
{
    const uint32_t WINDOWS = 8, STEP = 0x80;
    for (uint32_t w = 0; w < WINDOWS; ++w)
        nv_push_method(p, 0x1000 + w * STEP, w >> 1);
}

#define NV_HEAD_STEP 0x400u

// Первое обновление: режим без LUT. GOP оставляет окна в своём формате, и выходной
// LUT в одном обновлении с ними карта считает разнобоем. У nouveau то же самое.
static void nv_push_head(struct nv_disp_push *p, const struct nv_head_setup *h)
{
    const uint32_t USAGE = 4 | (1u << 4) | (1u << 8) | (1u << 12);
    const uint32_t SCALER_TWO_TAPS = 1 | (1u << 4);
    uint32_t o = h->head * NV_HEAD_STEP;
    nv_push_method(p, 0x204C + o, h->view_in);
    nv_push_method(p, 0x2058 + o, h->view_out);
    nv_push_method(p, 0x2064 + o, h->raster_size);
    nv_push_method(p, 0x2068 + o, h->sync_end);
    nv_push_method(p, 0x206C + o, h->blank_end);
    nv_push_method(p, 0x2070 + o, h->blank_start);
    nv_push_method(p, 0x2074 + o, h->blank2);
    nv_push_method(p, 0x2008 + o, h->interlace);
    nv_push_method(p, 0x200C + o, h->hz);
    nv_push_method(p, 0x2028 + o, h->hz_max);
    nv_push_method(p, 0x2030 + o, USAGE);
    nv_push_method(p, 0x2014 + o, SCALER_TWO_TAPS);
    nv_push_method(p, 0x2018 + o, h->dither);
    nv_push_method(p, 0x2000 + o, h->procamp);
    nv_push_method(p, 0x2004 + o, h->resource);
    nv_push_method(p, 0x2020 + o, h->display_id);
}

static void nv_push_head_lut(struct nv_disp_push *p,
                             const struct nv_head_setup *h)
{
    const uint32_t OLUT_CONTROL = 1 | (2u << 2) | ((4 + NV_LUT_ENTRIES + 1) << 8);
    uint32_t o = h->head * NV_HEAD_STEP;
    nv_push_method(p, 0x2280 + o, OLUT_CONTROL);
    nv_push_method(p, 0x2284 + o, 0xFFFFFFFFu);
    nv_push_method(p, 0x2288 + o, NV_CTX_VRAM);
    nv_push_method(p, 0x228C + o, (uint32_t)(h->olut >> 8));
}

static void nv_push_sor_control(struct nv_disp_push *p, uint32_t sor,
                                uint32_t value)
{
    nv_push_method(p, 0x300 + sor * 0x20, value);
}

static void nv_push_core_update(struct nv_disp_push *p, uint32_t windows,
                                uint32_t notify_offset, uint32_t cursors)
{
    const uint32_t NOTIFY_ON = 1u << 12;
    nv_push_method(p, 0x20C, notify_offset | NOTIFY_ON);
    nv_push_method(p, 0x218, cursors);
    nv_push_method(p, 0x21C, windows);
    nv_push_method(p, 0x200, 1);
    nv_push_method(p, 0x20C, 0);
}

static void nv_push_window(struct nv_disp_push *p,
                           const struct nv_window_setup *w)
{
    const uint32_t PITCH_SHIFT = 6,
                   ILUT_CONTROL = (2u << 2) | ((4 + NV_LUT_ENTRIES + 1) << 8);
    const uint32_t UNITY = 0x10000, DEPTH_SHIFT = 4, ALPHA_ONE = 255;
    const uint32_t BLEND = 2 | (2u << 4) | (4u << 8) | (4u << 12),
                   KEY_ALL = 0xFFFF0000u;
    const uint32_t STORAGE_ONE_GOB = 0;
    nv_push_method(p, 0x308, 1);
    nv_push_method(p, 0x224, nv_pack_pair(w->pixel_width ? w->pixel_width : w->width,
                                          w->pixel_height ? w->pixel_height : w->height));
    // У C67E поля раскладки нет, линейность задаёт контекст: бит 0x100000 в нём не стоит.
    nv_push_method(p, 0x228, STORAGE_ONE_GOB);
    nv_push_method(p, 0x22C, NV_PIXEL_A8R8G8B8);
    nv_push_method(p, 0x230, w->pitch >> PITCH_SHIFT);
    nv_push_method(p, 0x240, NV_CTX_FB);
    nv_push_method(p, 0x260, (uint32_t)(w->offset >> 8));
    nv_push_method(p, 0x290, 0);
    nv_push_method(p, 0x298, nv_pack_pair(w->pixel_width ? w->pixel_width : w->width,
                                          w->pixel_height ? w->pixel_height : w->height));
    nv_push_method(p, 0x2A4, nv_pack_pair(w->out_width, w->out_height));
    nv_push_method(p, 0x440, ILUT_CONTROL);
    nv_push_method(p, 0x444, NV_CTX_VRAM);
    nv_push_method(p, 0x448, (uint32_t)(w->ilut >> 8));
    for (uint32_t i = 0; i < 12; ++i)
        nv_push_method(p, 0x400 + i * 4, i % 5 ? 0 : UNITY);
    nv_push_method(p, 0x2EC, w->depth << DEPTH_SHIFT);
    nv_push_method(p, 0x2F0, ALPHA_ONE);
    nv_push_method(p, 0x2F4, BLEND);
    for (uint32_t key = 0x2F8; key <= 0x304; key += 4)
        nv_push_method(p, key, KEY_ALL);
    nv_push_method(p, 0x370, 1);
    nv_push_method(p, 0x374, w->window_mask);
    nv_push_method(p, 0x200, 1);
}

// Переворот на vblank: только адрес кадра и уведомление, остальное окно уже знает.
static void nv_push_flip(struct nv_disp_push *p, uint64_t offset,
                         uint32_t notify_offset)
{
    const uint32_t MIN_INTERVAL_ONE = 1;
    nv_push_method(p, 0x308, MIN_INTERVAL_ONE);
    nv_push_method(p, 0x21C, NV_CTX_SYNC);
    nv_push_method(p, 0x220, notify_offset);
    nv_push_method(p, 0x260, (uint32_t)(offset >> 8));
    nv_push_method(p, 0x370, 0);
    nv_push_method(p, 0x374, 0);
    nv_push_method(p, 0x200, 1);
}

static void nv_push_cursor(struct nv_disp_push *p, uint32_t head,
                           uint64_t offset)
{
    const uint32_t ENABLE = 1u << 31, SIZE_128 = 2u << 8, K1 = 0xFF,
                   CURSOR_K1 = 2u << 8, VIEWPORT_NEG_K1_SRC = 7u << 12;
    uint32_t o = head * NV_HEAD_STEP;
    nv_push_method(p, 0x209C + o, ENABLE | NV_PIXEL_A8R8G8B8 | SIZE_128);
    nv_push_method(p, 0x20A0 + o, K1 | CURSOR_K1 | VIEWPORT_NEG_K1_SRC);
    nv_push_method(p, 0x2088 + o, NV_CTX_VRAM);
    nv_push_method(p, 0x2090 + o, (uint32_t)(offset >> 8));
}

// Плоскость уже настроена: новый кадр, размер и позиция на vblank.
static void nv_push_plane_frame(struct nv_disp_push *p,
                                const struct nv_window_setup *w,
                                uint32_t notify_offset)
{
    const uint32_t PITCH_SHIFT = 6;
    nv_push_method(p, 0x224, nv_pack_pair(w->pixel_width, w->pixel_height));
    nv_push_method(p, 0x230, w->pitch >> PITCH_SHIFT);
    nv_push_method(p, 0x240, NV_CTX_FB);
    nv_push_method(p, 0x298, nv_pack_pair(w->pixel_width, w->pixel_height));
    nv_push_method(p, 0x2A4, nv_pack_pair(w->out_width, w->out_height));
    nv_push_flip(p, w->offset, notify_offset);
}

static void nv_push_plane_off(struct nv_disp_push *p)
{
    nv_push_method(p, 0x308, 0);
    nv_push_method(p, 0x240, 0);
    nv_push_method(p, 0x370, 0);
    nv_push_method(p, 0x374, 0);
    nv_push_method(p, 0x200, 1);
}

static uint32_t nv_ramht_hash(uint32_t chid, uint32_t handle)
{
    uint32_t hash = 0;
    uint32_t h = handle;
    for (; h; h >>= NV_RAMHT_BITS)
        hash ^= h & ((1u << NV_RAMHT_BITS) - 1);
    return hash ^ (chid << (NV_RAMHT_BITS - 4));
}

// image это начало памяти дисплея: сначала таблица, за ней сами описатели.
struct nv_disp_image {
    uint32_t *words;
    uint32_t next;
    uint32_t client;
};

static bool nv_disp_add_object(struct nv_disp_image *d, uint32_t chid,
                               uint32_t handle, uint32_t flags, uint64_t start,
                               uint64_t limit)
{
    const uint32_t ENTRIES = NV_RAMHT_BYTES / 8, CHID_SHIFT = 25,
                   OFFSET_SHIFT = 9, CLIENT_MASK = 0x3FFF;
    if (d->next + NV_DISP_OBJECT_SIZE > NV_DISP_IMAGE_BYTES)
        return false;
    uint32_t slot = nv_ramht_hash(chid, handle) & (ENTRIES - 1);
    for (uint32_t tries = 0; d->words[slot * 2] && tries < ENTRIES; ++tries)
        slot = (slot + 1) & (ENTRIES - 1);
    if (d->words[slot * 2])
        return false;
    uint32_t at = d->next / 4;
    d->words[at] = flags;
    d->words[at + 1] = (uint32_t)(start >> 8);
    d->words[at + 2] = (uint32_t)(start >> 40);
    d->words[at + 3] = (uint32_t)(limit >> 8);
    d->words[at + 4] = (uint32_t)(limit >> 40);
    d->words[slot * 2] = handle;
    d->words[slot * 2 + 1] =
        (chid << CHID_SHIFT) | (d->client & CLIENT_MASK) | (d->next << OFFSET_SHIFT);
    d->next += NV_DISP_OBJECT_SIZE;
    return true;
}

static uint16_t nv_lut_value(uint32_t i)
{
    return (uint16_t)(i * 0xFFFF / (NV_LUT_ENTRIES - 1));
}

// Входной LUT на Tu10x и новее хранит 16-битные числа с плавающей точкой.
static uint16_t nv_fixed_to_float16(uint16_t fixed)
{
    const int BIAS = 15, MANTISSA_SHIFT = 6;
    if (!fixed)
        return 0;
    int exponent = 0;
    while (--exponent && !(fixed & 0x8000))
        fixed = (uint16_t)(fixed << 1);
    uint32_t mantissa = (((uint32_t)fixed << 1) & 0xFFC0) >> MANTISSA_SHIFT;
    return (uint16_t)(((exponent + BIAS) << 10) | mantissa);
}

// Единичная таблица: nouveau на этих картах всегда её ставит, даже без гаммы.
static void nv_fill_lut(uint16_t *out, bool floating)
{
    uint32_t at = NV_LUT_HEADER / 2;
    for (uint32_t i = 0; i < NV_LUT_HEADER / 2; ++i)
        out[i] = 0;
    for (uint32_t i = 0; i <= NV_LUT_ENTRIES; ++i) {
        uint16_t fixed = nv_lut_value(i < NV_LUT_ENTRIES ? i : NV_LUT_ENTRIES - 1);
        uint16_t v = floating ? nv_fixed_to_float16(fixed) : fixed;
        out[at++] = v;
        out[at++] = v;
        out[at++] = v;
        out[at++] = 0;
    }
}

static const char *nv_read_arm_head(const struct nvidia_card *card,
                                    struct nv_head_setup *h, uint32_t *busy_sors)
{
    uint64_t bar0 = card->bar0;
    h->head = NV_HEAD_ACTIVE;
    h->procamp = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x00);
    h->resource = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x04);
    h->interlace = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x08);
    h->hz = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x0C);
    h->dither = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x18);
    h->display_id = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x20);
    h->hz_max = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x28);
    h->view_in = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x4C);
    h->view_out = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x58);
    h->raster_size = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x64);
    h->sync_end = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x68);
    h->blank_end = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x6C);
    h->blank_start = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x70);
    h->blank2 = nvidia_reg_read(bar0, NV_HEAD_ARM + 0x74);
    *busy_sors = 0;
    for (uint32_t s = 0; s < NV_MAX_SORS; ++s) {
        uint32_t control = nvidia_reg_read(bar0, NV_SOR_ARM + s * NV_SOR_STEP);
        if ((control & NV_SOR_OWNER_MASK) && !nvidia_is_bad_read(control))
            *busy_sors |= 1u << s;
    }
    if (nvidia_is_bad_read(h->raster_size) || nvidia_is_bad_read(h->hz) ||
        !*busy_sors)
        return "головка с рабочим столом не читается";
    return NULL;
}

static void nv_log_head(nvidia_log_fn log, const struct nv_head_setup *h,
                        const char *title)
{
    nv_log_line(log, title);
    nvidia_gsp_log_value(log, "растр", h->raster_size);
    nvidia_gsp_log_value(log, "синхро", h->sync_end);
    nvidia_gsp_log_value(log, "гашение конец", h->blank_end);
    nvidia_gsp_log_value(log, "гашение начало", h->blank_start);
    nvidia_gsp_log_value(log, "частота", h->hz);
    nvidia_gsp_log_value(log, "ресурс", h->resource);
    nvidia_gsp_log_value(log, "вид вход", h->view_in);
    nvidia_gsp_log_value(log, "вид выход", h->view_out);
    nvidia_gsp_log_value(log, "выход", h->display_id);
}

static const char *nv_assign_sor(const struct nvidia_card *card,
                                 uint32_t display_id, uint32_t busy,
                                 uint32_t *sor, nvidia_log_fn log)
{
    uint8_t p[NV_ASSIGN_SOR_SIZE];
    memset(p, 0, sizeof(p));
    nv_put32(p + 4, display_id);
    p[8] = (uint8_t)busy;
    uint32_t status = 0;
    const char *err = nvidia_gsp_rm_control(card, NV_RM_CLIENT, NV_RM_DISP,
                                            NV_DISP_ASSIGN_SOR, p, sizeof(p),
                                            &status, log);
    if (err)
        return err;
    if (status)
        return "GSP не дал SOR";
    for (uint32_t s = 0; s < NV_MAX_SORS; ++s) {
        if (nv_get32(p + NV_ASSIGN_SOR_LIST + s * NV_ASSIGN_SOR_ENTRY) &
            display_id) {
            *sor = s;
            return NULL;
        }
    }
    return "SOR не назначен";
}

// RM сам не читает EDID, и без этой команды считает выход DVI. Отказ не смертелен:
// монитор ещё может принять DVI, поэтому только пишу ответ в журнал.
static const char *nv_enable_hdmi(const struct nvidia_card *card,
                                  uint32_t display_id, nvidia_log_fn log)
{
    const uint32_t ENABLE_AT = 8;
    uint8_t p[NV_HDMI_ENABLE_SIZE];
    memset(p, 0, sizeof(p));
    nv_put32(p + 4, display_id);
    p[ENABLE_AT] = 1;
    uint32_t status = 0;
    const char *err = nvidia_gsp_rm_control(card, NV_RM_CLIENT, NV_RM_DISP,
                                            NV_DISP_HDMI_ENABLE, p, sizeof(p),
                                            &status, log);
    if (err)
        return err;
    nvidia_gsp_log_value(log, "ответ на включение HDMI", status);
    return NULL;
}

static const char *nv_write_luts(const struct nvidia_card *card)
{
    static uint16_t lut[NV_LUT_BYTES / 2];
    static uint32_t aligned[NV_LUT_BYTES / 4];
    volatile uint8_t *o = nv_vram_map(card, NV_VRAM_OLUT, NV_LUT_BYTES);
    volatile uint8_t *i = nv_vram_map(card, NV_VRAM_ILUT, NV_LUT_BYTES);
    if (!o || !i)
        return "LUT не отобразился";
    nv_fill_lut(lut, false);
    memcpy(aligned, lut, NV_LUT_BYTES);
    nv_vram_copy(o, aligned, NV_LUT_BYTES);
    nv_fill_lut(lut, true);
    memcpy(aligned, lut, NV_LUT_BYTES);
    nv_vram_copy(i, aligned, NV_LUT_BYTES);
    return NULL;
}

static const char *nv_write_objects(const struct nvidia_card *card,
                                    uint64_t fb_bytes)
{
    static uint32_t words[NV_DISP_IMAGE_BYTES / 4];
    static const uint32_t WINDOWS[] = {NV_WINDOW_FIRST, NV_WINDOW_SECOND,
                                       NV_WINDOW_FIRST + 1, NV_WINDOW_SECOND + 1};
    memset(words, 0, sizeof(words));
    struct nv_disp_image img;
    img.words = words;
    img.next = NV_RAMHT_BYTES;
    img.client = NV_RM_CLIENT;
    uint64_t end = fb_bytes - 1;
    bool ok = nv_disp_add_object(&img, NV_CHID_CORE, NV_CTX_SYNC,
                                 NV_CTXDMA_FLAGS_SYNC, NV_VRAM_SYNC,
                                 NV_VRAM_SYNC + NV_CTXDMA_SYNC_SIZE - 1);
    ok = ok && nv_disp_add_object(&img, NV_CHID_CORE, NV_CTX_VRAM,
                                  NV_CTXDMA_FLAGS_SYNC, 0, end);
    for (uint32_t wi = 0; wi < sizeof(WINDOWS) / sizeof(WINDOWS[0]); ++wi) {
        uint32_t w = WINDOWS[wi];
        ok = ok && nv_disp_add_object(&img, NV_CHID_WINDOW + w, NV_CTX_VRAM,
                                      NV_CTXDMA_FLAGS_SYNC, 0, end);
        ok = ok && nv_disp_add_object(&img, NV_CHID_WINDOW + w, NV_CTX_FB,
                                      NV_CTXDMA_FLAGS_FB, 0, end);
        ok = ok && nv_disp_add_object(&img, NV_CHID_WINDOW + w, NV_CTX_SYNC,
                                      NV_CTXDMA_FLAGS_SYNC, NV_VRAM_SYNC,
                                      NV_VRAM_SYNC + NV_CTXDMA_SYNC_SIZE - 1);
    }
    if (!ok)
        return "таблица объектов не сложилась";
    volatile uint8_t *map = nv_vram_map(card, NV_VRAM_DISP, NV_DISP_MEMORY_SIZE);
    if (!map)
        return "память дисплея не отобразилась";
    nv_vram_copy(map, words, NV_DISP_IMAGE_BYTES);
    return NULL;
}

static const char *nv_make_channel(const struct nvidia_card *card,
                                   struct nv_channel *c, uint32_t oclass,
                                   uint32_t instance, uint32_t user,
                                   nvidia_log_fn log)
{
    c->oclass = oclass;
    c->instance = instance;
    c->user = user;
    c->phys = nvidia_alloc_below(1, 1ull << 32);
    if (!c->phys)
        return "нет памяти под буфер команд";
    c->words = (uint32_t *)(uintptr_t)(c->phys + pmm_get_hhdmoffset());
    memset(c->words, 0, NV_PUSH_BYTES);
    c->push.data = c->words;
    c->push.cap = NV_PUSH_WORDS;
    c->push.count = 0;
    c->push.overflow = false;
    struct nvidia_gsp_handles in = nvidia_gsp_internal_handles();
    uint8_t pb[NV_PUSHBUFFER_SIZE];
    memset(pb, 0, sizeof(pb));
    nv_put32(pb, NV_ADDR_SYSMEM);
    nv_put64(pb + 8, c->phys);
    nv_put64(pb + 16, NV_PUSH_BYTES - 1);
    nv_put32(pb + 24, NV_CACHE_SNOOP);
    nv_put32(pb + 28, oclass);
    nv_put32(pb + 32, instance);
    pb[36] = 1;
    nv_put32(pb + 40, NV_PHYS_COHERENT);
    nv_put32(pb + 48, 1);
    uint32_t status = 0;
    const char *err = nvidia_gsp_rm_control(card, in.client, in.subdevice,
                                            NV_INTERNAL_PUSHBUFFER, pb,
                                            sizeof(pb), &status, log);
    if (err)
        return err;
    if (status)
        return "GSP не принял буфер команд";
    uint8_t args[NV_CHANNEL_PARAMS_SIZE];
    memset(args, 0, sizeof(args));
    nv_put32(args, instance);
    nv_put32(args + 32, 1);
    return nvidia_gsp_rm_alloc(card, NV_RM_DISP_ROOT,
                               (oclass << 16) | instance, oclass, args,
                               sizeof(args), log);
}

static void nv_kick(const struct nvidia_card *card, struct nv_channel *c)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    c->put = c->push.count * 4;
    nvidia_reg_write(card->bar0, c->user, c->put);
}

struct nv_wait_get_ctx {
    uint64_t bar0;
    uint32_t reg;
    uint32_t want;
};

static bool nv_wait_get_done(void *ctx)
{
    struct nv_wait_get_ctx *w = (struct nv_wait_get_ctx *)ctx;
    return nvidia_reg_read(w->bar0, w->reg) == w->want;
}

static bool nv_wait_get(const struct nvidia_card *card,
                        const struct nv_channel *c)
{
    struct nv_wait_get_ctx w = {card->bar0, c->user + NV_USER_GET, c->put};
    return nvidia_wait_ms(NV_GET_MS, nv_wait_get_done, &w);
}

// Каналы: core это 0, окно N это N+1. У каждого три слова состояния ошибки.
static void nv_log_exception(const struct nvidia_card *card, uint32_t chid,
                             nvidia_log_fn log)
{
    const uint32_t EXCEPTION = 0x611020, STEP = 12;
    uint32_t at = EXCEPTION + chid * STEP;
    nvidia_gsp_log_value(log, "канал", chid);
    nvidia_gsp_log_value(log, "исключение", nvidia_reg_read(card->bar0, at));
    nvidia_gsp_log_value(log, "данные", nvidia_reg_read(card->bar0, at + 4));
    nvidia_gsp_log_value(log, "код", nvidia_reg_read(card->bar0, at + 8));
}

// Снимок того, что реально оставила прошивка: при отказе с кодом без описания
// больше не на что опереться. В старших битах смещение метода, в младших значение.
static void nv_log_arm_state(const struct nvidia_card *card, nvidia_log_fn log)
{
    const uint32_t WINDOW_ARM = 0x689000, WINDOW_ARM_STEP = 0x80, WINDOWS = 8,
                   HEAD_SIZE = 0x300;
    for (uint32_t off = 0; off < HEAD_SIZE; off += 4) {
        uint32_t v = nvidia_reg_read(card->bar0, NV_HEAD_ARM + off);
        if (v && !nvidia_is_bad_read(v))
            nvidia_gsp_log_value(log, "ARM метод головки 0",
                                 ((uint64_t)off << 32) | v);
    }
    for (uint32_t w = 0; w < WINDOWS; ++w) {
        nvidia_gsp_log_value(log, "ARM владелец окна",
                             ((uint64_t)w << 32) |
                                 nvidia_reg_read(card->bar0,
                                                 WINDOW_ARM + w * WINDOW_ARM_STEP));
    }
    nvidia_gsp_log_value(log, "ARM SOR 0", nvidia_reg_read(card->bar0, NV_SOR_ARM));
}

static void nv_log_channel_error(const struct nvidia_card *card,
                                 nvidia_log_fn log)
{
    const uint32_t STATE = 0x6104E0, RASTER = 0x64, VIEW_IN = 0x4C,
                   HEAD_STEP = 0x400;
    nvidia_gsp_log_value(log, "core PUT", nvidia_reg_read(card->bar0, NV_USER_CORE));
    nvidia_gsp_log_value(log, "core GET",
                         nvidia_reg_read(card->bar0, NV_USER_CORE + NV_USER_GET));
    nvidia_gsp_log_value(log, "core состояние", nvidia_reg_read(card->bar0, STATE));
    nvidia_gsp_log_value(log, "окно 0 GET",
                         nvidia_reg_read(card->bar0, NV_USER_WINDOW + NV_USER_GET));
    nvidia_gsp_log_value(log, "окно 0 состояние",
                         nvidia_reg_read(card->bar0,
                                         STATE + 4 * (NV_CHID_WINDOW + NV_WINDOW_FIRST)));
    nvidia_gsp_log_value(log, "окно 2 GET",
                         nvidia_reg_read(card->bar0,
                                         NV_USER_WINDOW + NV_WINDOW_SECOND * NV_USER_STEP +
                                             NV_USER_GET));
    nvidia_gsp_log_value(log, "окно 2 состояние",
                         nvidia_reg_read(card->bar0,
                                         STATE + 4 * (NV_CHID_WINDOW + NV_WINDOW_SECOND)));
    nv_log_exception(card, NV_CHID_CORE, log);
    nv_log_exception(card, NV_CHID_WINDOW + NV_WINDOW_FIRST, log);
    nv_log_exception(card, NV_CHID_WINDOW + NV_WINDOW_SECOND, log);
    // Если здесь уже новые значения, обновление прошло, а не пришло только уведомление.
    nvidia_gsp_log_value(log, "ARM головка 0 вход",
                         nvidia_reg_read(card->bar0, NV_HEAD_ARM + VIEW_IN));
    nvidia_gsp_log_value(log, "ARM головка 1 растр",
                         nvidia_reg_read(card->bar0, NV_HEAD_ARM + HEAD_STEP + RASTER));
    nvidia_gsp_log_value(log, "ARM SOR 1",
                         nvidia_reg_read(card->bar0, NV_SOR_ARM + NV_SOR_STEP));
    nv_log_arm_state(card, log);
    nvidia_gsp_drain_messages(log);
}

static const char *nv_open_channels(const struct nvidia_card *card,
                                    nvidia_log_fn log)
{
    if (!nv_d.root_ready) {
        nv_log_line(log, "выделяю корень дисплея");
        const char *err = nvidia_gsp_rm_alloc(card, NV_RM_DEVICE, NV_RM_DISP_ROOT,
                                              NV_DISP_ROOT_CLASS, NULL, 0, log);
        if (err)
            return err;
        nv_d.root_ready = true;
    }
    nv_log_line(log, "канал core");
    const char *err = nv_make_channel(card, &nv_d.core, NV_DISP_CORE_CLASS, 0,
                                      NV_USER_CORE, log);
    if (err)
        return err;
    nv_log_line(log, "каналы окон");
    uint32_t first = NV_USER_WINDOW + NV_WINDOW_FIRST * NV_USER_STEP,
             second = NV_USER_WINDOW + NV_WINDOW_SECOND * NV_USER_STEP;
    err = nv_make_channel(card, &nv_d.first, NV_DISP_WNDW_CLASS, NV_WINDOW_FIRST,
                          first, log);
    if (err)
        return err;
    return nv_make_channel(card, &nv_d.second, NV_DISP_WNDW_CLASS,
                           NV_WINDOW_SECOND, second, log);
}

static struct nv_window_setup nv_window_for(uint32_t w, uint32_t h,
                                            uint32_t pitch, uint64_t offset)
{
    struct nv_window_setup s;
    memset(&s, 0, sizeof(s));
    s.window_mask = NV_WINDOW_MASK;
    s.width = w;
    s.height = h;
    s.pitch = pitch;
    s.out_width = w;
    s.out_height = h;
    s.offset = offset;
    s.ilut = NV_VRAM_ILUT;
    s.depth = 255;
    return s;
}

static void nv_reset_notify(volatile uint32_t *notify)
{
    for (uint32_t i = 0; i < 4; ++i)
        notify[i] = 0;
}

struct nv_wait_notify_ctx {
    volatile uint32_t *notify;
};

static bool nv_wait_notify_done(void *ctx)
{
    struct nv_wait_notify_ctx *w = (struct nv_wait_notify_ctx *)ctx;
    return (w->notify[0] >> NV_NOTIFY_SHIFT) == NV_NOTIFY_FINISHED;
}

static bool nv_wait_update(volatile uint32_t *notify, const char *title,
                           nvidia_log_fn log)
{
    struct nv_wait_notify_ctx w = {notify};
    bool done = nvidia_wait_ms(NV_NOTIFY_MS, nv_wait_notify_done, &w);
    nvidia_gsp_log_value(log, title, notify[0]);
    return done;
}

// Владельцев окон нельзя менять в обновлении, связанном с окнами: одним обновлением
// на всё карта отвечала INVALID_STATE, код 25. Поэтому сначала выходы, головки и владельцы.
static const char *nv_commit_heads(const struct nvidia_card *card,
                                   const struct nv_head_setup *first,
                                   const struct nv_head_setup *second,
                                   uint32_t sor_first, uint32_t sor_second,
                                   uint32_t protocol, volatile uint32_t *notify,
                                   nvidia_log_fn log)
{
    nv_push_sor_control(&nv_d.core.push, sor_first,
                        nvidia_reg_read(card->bar0,
                                        NV_SOR_ARM + sor_first * NV_SOR_STEP));
    nv_push_sor_control(&nv_d.core.push, sor_second,
                        nv_sor_control_for(NV_HEAD_SECOND, protocol));
    nv_push_head(&nv_d.core.push, first);
    nv_push_head(&nv_d.core.push, second);
    nv_push_window_owners(&nv_d.core.push);
    nv_push_core_update(&nv_d.core.push, 0, 0, 0);
    if (nv_d.core.push.overflow)
        return "буфер команд переполнен";
    nv_log_line(log, "первое обновление: головки и владельцы окон");
    nv_reset_notify(notify);
    nv_kick(card, &nv_d.core);
    return nv_wait_update(notify, "уведомление головок", log)
               ? NULL
               : "core не закончил первое обновление";
}

// Второе: окна ждут core, поэтому их команды уходят первыми.
static const char *nv_commit_windows(const struct nvidia_card *card,
                                     const struct nv_head_setup *first,
                                     const struct nv_head_setup *second,
                                     volatile uint32_t *notify,
                                     nvidia_log_fn log)
{
    uint32_t second_w = second->view_in & 0xFFFF, second_h = second->view_in >> 16;
    nv_push_head_lut(&nv_d.core.push, first);
    nv_push_head_lut(&nv_d.core.push, second);
    uint32_t first_w = first->view_in & 0xFFFF, first_h = first->view_in >> 16;
    struct nv_window_setup fw = nv_window_for(first_w, first_h, first_w * 4, NV_VRAM_FIRST);
    struct nv_window_setup sw = nv_window_for(second_w, second_h, second_w * 4, NV_VRAM_SECOND);
    nv_push_window(&nv_d.first.push, &fw);
    nv_push_window(&nv_d.second.push, &sw);
    nv_push_core_update(&nv_d.core.push, NV_WINDOW_MASK, 0, 0);
    if (nv_d.core.push.overflow || nv_d.first.push.overflow ||
        nv_d.second.push.overflow)
        return "буфер команд переполнен";
    nv_log_line(log, "второе обновление: LUT и окна");
    nv_reset_notify(notify);
    nv_kick(card, &nv_d.first);
    nv_kick(card, &nv_d.second);
    nv_kick(card, &nv_d.core);
    return nv_wait_update(notify, "уведомление окон", log)
               ? NULL
               : "core не закончил второе обновление";
}

static const char *nv_commit(const struct nvidia_card *card,
                             struct nv_head_setup first,
                             struct nv_head_setup second, uint32_t sor_first,
                             uint32_t sor_second, uint32_t protocol,
                             nvidia_log_fn log)
{
    first.olut = second.olut = NV_VRAM_OLUT;
    // Прошивка оставила вход 1920x1080 при выходе 3840x2560: кадр 16:9 растягивался на
    // панель 3:2. Раз головка наша, отдаём ей родной кадр, а масштаб считает рабочий стол.
    first.view_in = first.view_out;
    nvidia_gsp_log_value(log, "родной кадр", first.view_in);
    nv_push_core_init(&nv_d.core.push);
    nv_kick(card, &nv_d.core);
    if (!nv_wait_get(card, &nv_d.core))
        return "core не принял начальные команды";
    nv_log_line(log, "core принял начальные команды");
    volatile uint8_t *sync = nv_vram_map(card, NV_VRAM_SYNC, NV_CTXDMA_SYNC_SIZE);
    if (!sync)
        return "память уведомлений не отобразилась";
    nv_d.sync = sync;
    volatile uint32_t *notify = (volatile uint32_t *)(void *)sync;
    const char *err = nv_commit_heads(card, &first, &second, sor_first,
                                      sor_second, protocol, notify, log);
    if (err)
        return err;
    return nv_commit_windows(card, &first, &second, notify, log);
}

// Холодный коммит одной головки 0: SOR + головка, затем LUT + окно 0. Тот же
// двухфазный порядок, что у nv_commit/apply_mode, но без второй головки.
static const char *nv_commit_head0(const struct nvidia_card *card,
                                   struct nv_head_setup first, uint32_t sor,
                                   uint32_t protocol, nvidia_log_fn log)
{
    first.olut = NV_VRAM_OLUT;
    nv_push_core_init(&nv_d.core.push);
    nv_kick(card, &nv_d.core);
    if (!nv_wait_get(card, &nv_d.core))
        return "core не принял начальные команды";
    nv_log_line(log, "core принял начальные команды");
    volatile uint8_t *sync = nv_vram_map(card, NV_VRAM_SYNC, NV_CTXDMA_SYNC_SIZE);
    if (!sync)
        return "память уведомлений не отобразилась";
    nv_d.sync = sync;
    volatile uint32_t *notify = (volatile uint32_t *)(void *)sync;

    nv_push_sor_control(&nv_d.core.push, sor,
                        nv_sor_control_for(NV_HEAD_ACTIVE, protocol));
    nv_push_head(&nv_d.core.push, &first);
    nv_push_window_owners(&nv_d.core.push);
    nv_push_core_update(&nv_d.core.push, 0, 0, 0);
    if (nv_d.core.push.overflow)
        return "буфер команд переполнен";
    nv_log_line(log, "холодное обновление: головка 0 и владелец окна");
    nv_reset_notify(notify);
    nv_kick(card, &nv_d.core);
    if (!nv_wait_update(notify, "уведомление холодной головки", log))
        return "core не закончил обновление головки";

    struct nv_window_setup fw = nv_window_for(first.view_in & 0xFFFF,
                                              first.view_in >> 16,
                                              (first.view_in & 0xFFFF) * 4,
                                              NV_VRAM_FIRST);
    nv_push_head_lut(&nv_d.core.push, &first);
    nv_push_window(&nv_d.first.push, &fw);
    nv_push_core_update(&nv_d.core.push, 1u << NV_WINDOW_FIRST, 0, 0);
    if (nv_d.core.push.overflow || nv_d.first.push.overflow)
        return "буфер команд переполнен";
    nv_log_line(log, "холодное обновление: LUT и окно 0");
    nv_reset_notify(notify);
    nv_kick(card, &nv_d.first);
    nv_kick(card, &nv_d.core);
    return nv_wait_update(notify, "уведомление холодного окна", log)
               ? NULL
               : "core не закончил обновление окна";
}

static void nv_fill_black(volatile uint8_t *fb_mem, uint32_t width,
                          uint32_t height)
{
    volatile uint32_t *words = (volatile uint32_t *)(void *)fb_mem;
    for (uint64_t i = 0; i < (uint64_t)width * height; ++i)
        words[i] = 0xFF000000u;
}

static const struct nvidia_gsp_output *nv_active_output(
    const struct nvidia_gsp_display *display)
{
    for (int i = 0; i < display->count; ++i)
        if (display->outputs[i].head == (int)NV_HEAD_ACTIVE)
            return &display->outputs[i];
    return NULL;
}

// Полосы видны сразу, даже если рабочий стол потом не подключится к новому экрану.
static void nv_fill_second(volatile uint8_t *fb_mem, uint32_t width,
                           uint32_t height)
{
    const uint32_t STRIPE = 64, DARK = 0xFF203060u, LIGHT = 0xFF304880u;
    for (uint32_t y = 0; y < height; ++y) {
        volatile uint32_t *row =
            (volatile uint32_t *)(void *)(fb_mem + (uint64_t)y * width * 4);
        for (uint32_t x = 0; x < width; ++x)
            row[x] = ((x + y) / STRIPE) & 1 ? LIGHT : DARK;
    }
}

static const struct nvidia_gsp_output *nv_find_dark_output(
    const struct nvidia_gsp_display *display)
{
    for (int i = 0; i < display->count; ++i) {
        const struct nvidia_gsp_output *o = &display->outputs[i];
        if (!nvidia_dark_problem(o->connected, o->head, o->edid_read,
                                 o->timing.valid))
            return o;
    }
    return NULL;
}

static const char *nv_light_up(const struct nvidia_card *card,
                               const struct nvidia_gsp_display *display,
                               const struct nvidia_gsp_output *o,
                               volatile uint8_t *mem, nvidia_log_fn log)
{
    struct nv_head_setup active;
    uint32_t busy = 0;
    const char *err = nv_read_arm_head(card, &active, &busy);
    if (err)
        return err;
    // Регистр отдаёт 0: идентификатор выхода знает только опрос.
    for (int i = 0; i < display->count; ++i) {
        if (display->outputs[i].head == (int)NV_HEAD_ACTIVE)
            active.display_id = display->outputs[i].display_id;
    }
    nv_d.active_display_id = active.display_id;
    nv_log_head(log, &active, "головка 0 как есть");
    struct nv_head_setup second = nv_head_from_timing(NV_HEAD_SECOND, o->display_id, &o->timing);
    nv_log_head(log, &second, "головка 1 план");
    uint32_t sor_first = 0, sor_second = 0;
    while (sor_first < NV_MAX_SORS && !(busy & (1u << sor_first)))
        ++sor_first;
    nvidia_gsp_log_value(log, "занятый SOR", sor_first);
    err = nv_assign_sor(card, o->display_id, busy, &sor_second, log);
    if (err)
        return err;
    nvidia_gsp_log_value(log, "SOR второго монитора", sor_second);
    nvidia_gsp_log_value(log, "протокол второго монитора", o->protocol);
    if (o->display_port) {
        struct nvidia_dp_link link;
        err = nvidia_dp_train(card, o->display_id, &o->timing, &link, log);
        if (err)
            return err;
        err = nvidia_dp_config_stream(card, NV_HEAD_SECOND, sor_second,
                                      o->protocol, &o->timing, &link, log);
        if (err)
            return err;
    } else {
        err = nv_enable_hdmi(card, o->display_id, log);
        if (err)
            return err;
    }
    struct nvidia_state_regs regs = nvidia_read_state_regs(card);
    struct nvidia_card_state s = nvidia_decode_state(&regs);
    err = nv_write_objects(card, nvidia_usable_fb_bytes(card->chip.chipset, &s));
    if (err)
        return err;
    err = nv_write_luts(card);
    if (err)
        return err;
    nv_fill_second(mem, o->timing.width, o->timing.height);
    // Только теперь попытка необратима. Всё, что отказало раньше, можно повторить без выключения.
    nv_d.tried = true;
    err = nv_open_channels(card, log);
    if (err)
        return err;
    return nv_commit(card, active, second, sor_first, sor_second, o->protocol,
                     log);
}

// Холодный запуск: ни одна головка не светится (GOP живёт на другой карте,
// например Intel iGPU ноутбука с внешним HDMI на NVIDIA). Тёмный выход
// зажигаем на головку 0 кадром NV_VRAM_FIRST; дальше этот выход ведёт
// обычный путь головки 0 (apply_mode/flip через первый канал).
static const char *nv_light_up_cold(const struct nvidia_card *card,
                                    const struct nvidia_gsp_output *o,
                                    volatile uint8_t *mem, nvidia_log_fn log)
{
    struct nv_head_setup head =
        nv_head_from_timing(NV_HEAD_ACTIVE, o->display_id, &o->timing);
    nv_log_head(log, &head, "холодная головка 0 план");
    uint32_t sor = 0;
    const char *err = nv_assign_sor(card, o->display_id, 0, &sor, log);
    if (err)
        return err;
    nvidia_gsp_log_value(log, "SOR внешнего монитора", sor);
    nvidia_gsp_log_value(log, "протокол внешнего монитора", o->protocol);
    if (o->display_port) {
        struct nvidia_dp_link link;
        err = nvidia_dp_train(card, o->display_id, &o->timing, &link, log);
        if (err)
            return err;
        err = nvidia_dp_config_stream(card, NV_HEAD_ACTIVE, sor,
                                      o->protocol, &o->timing, &link, log);
        if (err)
            return err;
    } else {
        err = nv_enable_hdmi(card, o->display_id, log);
        if (err)
            return err;
    }
    struct nvidia_state_regs regs = nvidia_read_state_regs(card);
    struct nvidia_card_state s = nvidia_decode_state(&regs);
    err = nv_write_objects(card, nvidia_usable_fb_bytes(card->chip.chipset, &s));
    if (err)
        return err;
    err = nv_write_luts(card);
    if (err)
        return err;
    nv_fill_second(mem, o->timing.width, o->timing.height);
    // Только теперь попытка необратима. Всё, что отказало раньше, можно повторить без выключения.
    nv_d.tried = true;
    err = nv_open_channels(card, log);
    if (err)
        return err;
    nv_log_line(log, "холодный коммит головки 0");
    return nv_commit_head0(card, head, sor, o->protocol, log);
}

// Холодный выход физически на головке 0, но при регистрации ему дали маску
// второй головки (выход был тёмным). Возвращаем подключённый коннектор с
// совпадающим режимом на crtc 0, иначе DRM-modeset уйдёт в неподдерживаемый.
static void nv_fix_cold_connector(const struct nvidia_card *card,
                                  const struct nvidia_gsp_output *o)
{
    struct drm_device *dev = card ? card->drm : NULL;
    if (!dev)
        return;
    for (int i = 0; i < dev->connector_count; ++i) {
        struct drm_connector_info *c = &dev->connectors[i];
        if (!c->connected || c->crtc_mask != 2u)
            continue;
        if (c->mode_count == 0) {
            c->crtc_mask = 1u;
            return;
        }
        for (int m = 0; m < c->mode_count; ++m) {
            if (c->modes[m].width == o->timing.width &&
                c->modes[m].height == o->timing.height) {
                c->crtc_mask = 1u;
                return;
            }
        }
    }
}

const char *nvidia_disp_prepare_memory(const struct nvidia_card *card,
                                       nvidia_log_fn log)
{
    if (nv_d.memory_ready)
        return NULL;
    volatile uint8_t *map = nv_vram_map(card, NV_VRAM_DISP, NV_DISP_MEMORY_SIZE);
    if (!map)
        return "память дисплея не отобразилась";
    volatile uint32_t *words = (volatile uint32_t *)(void *)map;
    for (uint32_t i = 0; i < NV_DISP_MEMORY_SIZE / 4; ++i)
        words[i] = 0;
    struct nvidia_gsp_handles in = nvidia_gsp_internal_handles();
    uint8_t p[NV_WRITE_INST_SIZE];
    memset(p, 0, sizeof(p));
    nv_put64(p, NV_VRAM_DISP);
    nv_put64(p + 8, NV_DISP_MEMORY_SIZE);
    nv_put32(p + 16, NV_ADDR_FBMEM);
    nv_put32(p + 20, NV_WRITECOMBINED);
    uint32_t status = 0;
    const char *err = nvidia_gsp_rm_control(card, in.client, in.subdevice,
                                            NV_INTERNAL_WRITE_INST_MEM, p,
                                            sizeof(p), &status, log);
    if (err)
        return err;
    if (status)
        return "GSP не принял память дисплея";
    nv_d.memory_ready = true;
    return NULL;
}

/* Modeset головки 0 по готовому таймингу (из DRM set_mode). Каналы дисплея
 * уже открыты GSP bring-up (nv_d.lit): перепрограммируем головку и окно 0,
 * SOR/линк не трогаем - выход уже обучен под этот display_id. */
const char *nvidia_disp_apply_mode(const struct nvidia_card *card, int head,
                                   const struct nvidia_display_timing *t,
                                   nvidia_log_fn log)
{
    if (!card || !t || !t->valid)
        return "тайминг режима не задан";
    if (head != 0)
        return "modeset пока только для головки 0";
    if (!nv_d.lit || !nv_d.sync)
        return "дисплей не зажжён: нужен GSP bring-up";
    if ((uint64_t)t->width * t->height * 4ull > NV_FRAME_BYTES)
        return "кадр режима не влезает в область первого экрана";
    struct nv_head_setup active;
    uint32_t busy = 0;
    const char *err = nv_read_arm_head(card, &active, &busy);
    if (err)
        return err;
    if (active.view_out == nv_pack_pair(t->width, t->height) &&
        active.raster_size == nv_pack_pair(t->width + t->h_blank,
                                           t->height + t->v_blank))
        return NULL; /* этот режим уже стоит */
    uint32_t sor = 0;
    while (sor < NV_MAX_SORS && !(busy & (1u << sor)))
        ++sor;
    uint32_t did = nv_d.active_display_id ? nv_d.active_display_id
                                          : active.display_id;
    struct nv_head_setup h = nv_head_from_timing(NV_HEAD_ACTIVE, did, t);
    h.olut = NV_VRAM_OLUT;
    h.view_in = h.view_out;
    volatile uint32_t *notify = (volatile uint32_t *)(void *)nv_d.sync;

    /* Фаза 1: SOR как есть + головка (владельцев окон не трогаем). */
    nv_push_sor_control(&nv_d.core.push, sor,
                        nvidia_reg_read(card->bar0,
                                        NV_SOR_ARM + sor * NV_SOR_STEP));
    nv_push_head(&nv_d.core.push, &h);
    nv_push_core_update(&nv_d.core.push, 0, 0, 0);
    if (nv_d.core.push.overflow)
        return "буфер команд переполнен";
    nv_log_line(log, "modeset: обновление головки 0");
    nv_reset_notify(notify);
    nv_kick(card, &nv_d.core);
    if (!nv_wait_update(notify, "уведомление головки modeset", log))
        return "core не закончил modeset головки";

    /* Фаза 2: LUT + окно 0 под новый размер кадра. */
    struct nv_window_setup w = nv_window_for(t->width, t->height,
                                             t->width * 4, NV_VRAM_FIRST);
    nv_push_head_lut(&nv_d.core.push, &h);
    nv_push_window(&nv_d.first.push, &w);
    nv_push_core_update(&nv_d.core.push, 1u << NV_WINDOW_FIRST, 0, 0);
    if (nv_d.core.push.overflow || nv_d.first.push.overflow)
        return "буфер команд переполнен";
    nv_log_line(log, "modeset: обновление окна 0");
    nv_reset_notify(notify);
    nv_kick(card, &nv_d.first);
    nv_kick(card, &nv_d.core);
    if (!nv_wait_update(notify, "уведомление окна modeset", log))
        return "core не закончил modeset окна";
    nv_d.first_w = t->width;
    nv_d.first_h = t->height;
    return NULL;
}

static uint32_t nv_head_milli_hz(const struct nvidia_card *card, uint32_t head)
{
    const uint32_t PIXEL_CLOCK_MASK = 0x7FFFFFFF;
    uint32_t base = NV_HEAD_ARM + head * 0x400;
    uint32_t raster = nvidia_reg_read(card->bar0, base + 0x64),
             hz = nvidia_reg_read(card->bar0, base + 0x0C) & PIXEL_CLOCK_MASK;
    uint64_t total = (uint64_t)(raster & 0xFFFF) * (raster >> 16);
    return !total || nvidia_is_bad_read(raster)
               ? 0
               : (uint32_t)((uint64_t)hz * 1000 / total);
}

int nvidia_disp_head_milli_hz(const struct nvidia_card *card, int head)
{
    if (!card || head < 0 || head >= NV_HEADS)
        return 0;
    return (int)nv_head_milli_hz(card, (uint32_t)head);
}

static volatile uint32_t *nv_notify_at(uint32_t offset)
{
    return (volatile uint32_t *)(void *)(nv_d.sync + offset);
}

// Буфер команд кольцевой: в конце прыжок на начало. PUT нельзя делать равным GET,
// поэтому сначала жду, что карта ушла с нуля. Переворотов шестьдесят в секунду,
// без этого буфер кончился бы за секунду работы.
static bool nv_reserve(const struct nvidia_card *card, struct nv_channel *c,
                       uint32_t words)
{
    if (c->push.count + words + 1 < NV_PUSH_WORDS)
        return true;
    if (!nvidia_reg_read(card->bar0, c->user + NV_USER_GET) &&
        !nv_wait_get(card, c))
        return false;
    c->words[c->push.count] = NV_JUMP_TO_START;
    c->push.count = 0;
    nv_kick(card, c);
    return nv_wait_get(card, c);
}

static struct nv_channel *nv_window_of(int head)
{
    return head ? &nv_d.second : &nv_d.first;
}

static void nv_flip_to(int head, int buffer)
{
    static const uint64_t FRAMES[NV_HEADS][2] = {
        {NV_VRAM_FIRST, NV_VRAM_FIRST_SPARE},
        {NV_VRAM_SECOND, NV_VRAM_SECOND_SPARE}};
    const uint32_t WORDS = 14;
    struct nv_channel *c = nv_window_of(head);
    if (!nv_reserve(&nv_d.card, c, WORDS))
        return;
    uint32_t offset = NV_NOTIFY_FLIP_BASE + (uint32_t)head * NV_NOTIFY_STEP;
    nv_reset_notify(nv_notify_at(offset));
    nv_push_flip(&c->push, FRAMES[head][buffer & 1], offset);
    nv_kick(&nv_d.card, c);
}

void nvidia_disp_flip(int head, int buffer)
{
    if (head < 0 || head >= NV_HEADS || !nv_d.lit)
        return;
    nv_flip_to(head, buffer);
}

bool nvidia_disp_flip_done(int head)
{
    if (head < 0 || head >= NV_HEADS || !nv_d.sync)
        return false;
    return (nv_notify_at(NV_NOTIFY_FLIP_BASE + (uint32_t)head * NV_NOTIFY_STEP)[0] >>
            NV_NOTIFY_SHIFT) != 0;
}

static const char *nv_open_cursor_channel(const struct nvidia_card *card,
                                          uint32_t head, nvidia_log_fn log)
{
    struct nvidia_gsp_handles in = nvidia_gsp_internal_handles();
    uint8_t pb[NV_PUSHBUFFER_SIZE];
    memset(pb, 0, sizeof(pb));
    nv_put32(pb + 28, NV_CURSOR_CLASS);
    nv_put32(pb + 32, head);
    uint32_t status = 0;
    const char *err = nvidia_gsp_rm_control(card, in.client, in.subdevice,
                                            NV_INTERNAL_PUSHBUFFER, pb,
                                            sizeof(pb), &status, log);
    if (err)
        return err;
    if (status)
        return "GSP не принял канал курсора";
    uint8_t args[NV_CURSOR_ALLOC_SIZE];
    memset(args, 0, sizeof(args));
    nv_put32(args, head);
    return nvidia_gsp_rm_alloc(card, NV_RM_DISP_ROOT,
                               (NV_CURSOR_CLASS << 16) | head, NV_CURSOR_CLASS,
                               args, sizeof(args), log);
}

static void nv_cursor_point(int head, int x, int y)
{
    uint32_t user = NV_USER_CURSOR + (uint32_t)head * NV_USER_STEP;
    nvidia_reg_write(nv_d.card.bar0, user + NV_PIO_POINT,
                     nv_pack_pair((uint32_t)x & 0xFFFF, (uint32_t)y & 0xFFFF));
    nvidia_reg_write(nv_d.card.bar0, user + NV_PIO_UPDATE, 1);
}

void nvidia_disp_cursor_point(int head, int x, int y)
{
    if (head < 0 || head >= NV_HEADS)
        return;
    nv_cursor_point(head, x, y);
}

void nvidia_disp_cursor_image(int head, const uint32_t *pixels)
{
    if (head < 0 || head >= NV_HEADS || !nv_d.cursor_image[head] || !pixels)
        return;
    nv_copy_to_card(nv_d.cursor_image[head], pixels, NV_CURSOR_SIDE,
                    NV_CURSOR_SIDE, NV_CURSOR_SIDE * 4, NV_CURSOR_SIDE);
}

static bool nv_plane_ready(struct nv_plane *pl, uint32_t offset)
{
    if (!pl->pending)
        return true;
    if (!(nv_notify_at(offset)[0] >> NV_NOTIFY_SHIFT))
        return false;
    pl->pending = false;
    return true;
}

static const char *nv_open_plane(int head, struct nv_plane *pl,
                                 nvidia_log_fn log)
{
    uint32_t w = (uint32_t)head * 2 + 1;
    const char *err = nv_make_channel(&nv_d.card, &pl->window, NV_DISP_WNDW_CLASS,
                                      w, NV_USER_WINDOW + w * NV_USER_STEP, log);
    if (err)
        return err;
    err = nv_make_channel(&nv_d.card, &pl->imm, NV_WIMM_CLASS, w,
                          NV_USER_WIMM + w * NV_USER_STEP, log);
    if (err)
        return err;
    for (int b = 0; b < 2; ++b) {
        uint64_t at = NV_VRAM_PLANE + ((uint64_t)head * 2 + (uint64_t)b) * NV_FRAME_BYTES;
        pl->frames[b] = (volatile uint8_t *)nvidia_vram_map(&nv_d.card, at,
                                                            NV_FRAME_BYTES, true);
        if (!pl->frames[b])
            return "кадр плоскости не отобразился";
    }
    return NULL;
}

// Первое включение окна идёт вместе с core, дальше окно живёт само.
static const char *nv_first_plane_frame(int head, struct nv_plane *pl,
                                        const struct nv_window_setup *s)
{
    uint32_t w = (uint32_t)head * 2 + 1;
    struct nv_window_setup first = *s;
    first.window_mask = 1u << w;
    first.width = s->out_width;
    first.height = s->out_height;
    first.ilut = NV_VRAM_ILUT;
    nv_push_window(&pl->window.push, &first);
    nv_push_core_update(&nv_d.core.push, first.window_mask, 0, 0);
    if (pl->window.push.overflow || nv_d.core.push.overflow)
        return "буфер команд переполнен";
    volatile uint32_t *notify = nv_notify_at(0);
    nv_reset_notify(notify);
    nv_kick(&nv_d.card, &pl->window);
    nv_kick(&nv_d.card, &nv_d.core);
    return nv_wait_update(notify, "уведомление плоскости", NULL)
               ? NULL
               : "core не включил плоскость";
}

bool nvidia_disp_plane_show(int head, const uint32_t *pixels, uint32_t width,
                            uint32_t height, uint32_t stride,
                            uint32_t out_width, uint32_t out_height, int x,
                            int y)
{
    const uint32_t WORDS = 32;
    if (head < 0 || head >= NV_HEADS || !nv_d.lit || !pixels)
        return false;
    struct nv_plane *pl = &nv_g_plane[head];
    if (pl->failed)
        return false;
    if (!pl->open) {
        const char *err = nv_open_plane(head, pl, NULL);
        if (err) {
            klog_loginfo("[nvidia] плоскость: %s\n\r", err);
            pl->failed = true;
            return false;
        }
        pl->open = true;
    }
    uint32_t offset = NV_NOTIFY_PLANE_BASE + (uint32_t)head * NV_NOTIFY_STEP;
    if (!nv_plane_ready(pl, offset))
        return true;
    int back = pl->buffer ^ 1;
    uint32_t pitch = ((width * 4 + 63) & ~63u);
    nv_copy_to_card(pl->frames[back], pixels, width, height, pitch, stride);
    struct nv_window_setup s;
    memset(&s, 0, sizeof(s));
    s.pixel_width = width;
    s.pixel_height = height;
    s.pitch = pitch;
    s.out_width = out_width;
    s.out_height = out_height;
    s.offset = NV_VRAM_PLANE + ((uint64_t)head * 2 + (uint64_t)back) * NV_FRAME_BYTES;
    s.depth = 254;
    if (!nv_reserve(&nv_d.card, &pl->window, WORDS) ||
        !nv_reserve(&nv_d.card, &pl->imm, 4)) {
        pl->failed = true;
        return false;
    }
    if (x != pl->x || y != pl->y) {
        nv_push_method(&pl->imm.push, 0x208,
                       nv_pack_pair((uint32_t)x, (uint32_t)y));
        nv_push_method(&pl->imm.push, 0x200, 1);
        nv_kick(&nv_d.card, &pl->imm);
        pl->x = x;
        pl->y = y;
    }
    if (!pl->shown) {
        static bool enabled[NV_HEADS];
        if (!enabled[head]) {
            const char *err = nv_first_plane_frame(head, pl, &s);
            if (err) {
                klog_loginfo("[nvidia] плоскость: %s\n\r", err);
                pl->failed = true;
                return false;
            }
            enabled[head] = true;
            pl->shown = true;
            pl->buffer = back;
            return true;
        }
        pl->shown = true;
    }
    nv_reset_notify(nv_notify_at(offset));
    nv_push_plane_frame(&pl->window.push, &s, offset);
    nv_kick(&nv_d.card, &pl->window);
    pl->pending = true;
    pl->buffer = back;
    return true;
}

void nvidia_disp_plane_hide(int head)
{
    if (head < 0 || head >= NV_HEADS)
        return;
    struct nv_plane *pl = &nv_g_plane[head];
    if (!pl->shown)
        return;
    pl->shown = false;
    pl->pending = false;
    if (!nv_reserve(&nv_d.card, &pl->window, 12))
        return;
    nv_push_plane_off(&pl->window.push);
    nv_kick(&nv_d.card, &pl->window);
}

// Что видно, когда core не ответил: стоит ли он на команде (GET != PUT) или ждёт
// пары, и что говорят каналы курсора. Номера каналов курсора у GSP 73 и 74.
static void nv_log_cursor_state(nvidia_log_fn log)
{
    const uint32_t STATE = 0x6104E0, CHID_CURSOR = 73;
    nvidia_gsp_log_value(log, "core PUT",
                         nvidia_reg_read(nv_d.card.bar0, NV_USER_CORE));
    nvidia_gsp_log_value(log, "core GET",
                         nvidia_reg_read(nv_d.card.bar0, NV_USER_CORE + NV_USER_GET));
    nvidia_gsp_log_value(log, "core состояние",
                         nvidia_reg_read(nv_d.card.bar0, STATE));
    nv_log_exception(&nv_d.card, NV_CHID_CORE, log);
    for (uint32_t h = 0; h < (uint32_t)NV_HEADS; ++h) {
        nvidia_gsp_log_value(log, "курсор, головка", h);
        nvidia_gsp_log_value(log, "курсор состояние",
                             nvidia_reg_read(nv_d.card.bar0,
                                             STATE + 4 * (CHID_CURSOR + h)));
        nvidia_gsp_log_value(log, "курсор FREE",
                             nvidia_reg_read(nv_d.card.bar0,
                                             NV_USER_CURSOR + h * NV_USER_STEP + NV_PIO_FREE));
        nv_log_exception(&nv_d.card, CHID_CURSOR + h, log);
    }
}

// Включается отдельно от второго монитора и поверх рабочего экрана. Ошибка core
// тут ничего не ломает: картинка уже идёт через окна, а курсор останется программным.
const char *nvidia_disp_cursor_enable(nvidia_log_fn log)
{
    if (nv_d.cursor_on)
        return NULL;
    if (nv_d.cursor_failed)
        return "аппаратный курсор уже отказал, нужна перезагрузка";
    if (!nv_d.lit)
        return "нет каналов дисплея";
    for (int h = 0; h < NV_HEADS; ++h) {
        if (nv_d.cold && h == (int)NV_HEAD_SECOND)
            continue; /* холодной головки 1 нет: курсор только на внешнем */
        uint64_t at = NV_VRAM_CURSOR + (uint64_t)h * NV_CURSOR_STEP_V;
        nv_d.cursor_image[h] = nv_vram_map(&nv_d.card, at, NV_CURSOR_STEP_V);
        if (!nv_d.cursor_image[h])
            return "картинка курсора не отобразилась";
        volatile uint32_t *img = (volatile uint32_t *)(void *)nv_d.cursor_image[h];
        for (uint32_t i = 0; i < NV_CURSOR_STEP_V / 4; ++i)
            img[i] = 0;
        const char *err = nv_open_cursor_channel(&nv_d.card, (uint32_t)h, log);
        if (err) {
            nv_d.cursor_failed = true;
            return err;
        }
        nv_cursor_point(h, 0, 0);
        nv_push_cursor(&nv_d.core.push, (uint32_t)h, at);
    }
    nv_push_core_update(&nv_d.core.push, 0, 0, 0);
    if (nv_d.core.push.overflow) {
        nv_d.cursor_failed = true;
        return "буфер команд переполнен";
    }
    volatile uint32_t *notify = nv_notify_at(0);
    nv_reset_notify(notify);
    nv_kick(&nv_d.card, &nv_d.core);
    if (!nv_wait_update(notify, "уведомление курсора", log)) {
        nv_log_cursor_state(log);
        for (int h = 0; h < NV_HEADS; ++h) {
            if (nv_d.cold && h == (int)NV_HEAD_SECOND)
                continue;
            nv_cursor_point(h, 0, 0);
        }
        if (!nv_wait_update(notify, "уведомление курсора, второй UPDATE", log)) {
            nv_log_cursor_state(log);
            nv_d.cursor_failed = true;
            return "core не включил курсор";
        }
        nvidia_gsp_log_value(log, "курсор включён со второго UPDATE", 1);
    }
    nvidia_gsp_log_value(log, "курсор включён", 1);
    nv_d.cursor_on = true;
    return NULL;
}

bool nvidia_disp_lit(void)
{
    return nv_d.lit;
}

bool nvidia_disp_cold(void)
{
    return nv_d.cold;
}

volatile uint8_t *nvidia_second_fb(uint32_t *w_out, uint32_t *h_out)
{
    if (w_out)
        *w_out = nv_d.second_w;
    if (h_out)
        *h_out = nv_d.second_h;
    return nv_d.second_mem;
}

volatile uint8_t *nvidia_first_fb(uint32_t *w_out, uint32_t *h_out)
{
    if (w_out)
        *w_out = nv_d.first_w;
    if (h_out)
        *h_out = nv_d.first_h;
    return nv_d.first_mem;
}

struct nvidia_second_screen nvidia_gsp_second_screen(const struct nvidia_card *card,
                                                     nvidia_log_fn log)
{
    struct nvidia_second_screen r;
    memset(&r, 0, sizeof(r));
    if (nv_d.lit) {
        r.problem = "второй монитор уже включён";
        return r;
    }
    if (nv_d.tried) {
        r.problem = "каналы уже созданы, для новой попытки выключите компьютер";
        return r;
    }
    struct nvidia_gsp_display display = nvidia_gsp_display(card, log);
    if (display.problem) {
        r.problem = display.problem;
        return r;
    }
    const struct nvidia_gsp_output *o = nv_find_dark_output(&display);
    if (!o) {
        r.problem = "нет подключённого тёмного выхода с понятным режимом";
        return r;
    }
    nvidia_gsp_log_value(log, "включаю выход", o->display_id);
    uint64_t bytes = (uint64_t)o->timing.width * o->timing.height * 4;
    {
        /* Головка 0 тёмная (GOP живёт на другой карте - Intel): внешний выход
           зажигаем холодно на головку 0 кадром NV_VRAM_FIRST. Дальше его
           ведёт обычный путь головки 0 (apply_mode, flip, CardBlit). */
        struct nv_head_setup arm;
        uint32_t busy_sors = 0;
        const char *arm_err = nv_read_arm_head(card, &arm, &busy_sors);
        if (arm_err) {
            nv_log_line(log, arm_err); /* головка 0 тёмная: холодный запуск */
            volatile uint8_t *cmem = (volatile uint8_t *)nvidia_vram_map(
                card, NV_VRAM_FIRST, bytes, true);
            if (!cmem) {
                r.problem = "кадр не отобразился";
                return r;
            }
            r.problem = nv_light_up_cold(card, o, cmem, log);
            if (r.problem)
                nv_log_channel_error(card, log);
            nvidia_gsp_restore_bar1(card, log);
            nvidia_gsp_drain_messages(log);
            if (r.problem)
                return r;
            nv_d.lit = true;
            nv_d.cold = true;
            nv_d.active_display_id = o->display_id;
            nv_d.card = *card;
            r.ok = true;
            r.cold = true;
            nvidia_gsp_keep_draining();
            r.width = o->timing.width;
            r.height = o->timing.height;
            nvidia_gsp_log_value(log, "голова 0 после, растр",
                                 nvidia_reg_read(card->bar0, NV_HEAD_ARM + 0x64));
            nvidia_gsp_log_value(log, "частота внешнего, мГц",
                                 nv_head_milli_hz(card, NV_HEAD_ACTIVE));
            volatile uint8_t *cspare = (volatile uint8_t *)nvidia_vram_map(
                card, NV_VRAM_FIRST_SPARE, bytes, true);
            nvidia_ce_register_frame(cmem, NV_VRAM_FIRST, bytes);
            if (cspare)
                nvidia_ce_register_frame(cspare, NV_VRAM_FIRST_SPARE, bytes);
            /* Экспорт для WM (CardBlit-цель): первый экран этой карты. */
            nv_d.first_mem = cmem;
            nv_d.first_w = o->timing.width;
            nv_d.first_h = o->timing.height;
            if (card->drm) {
                /* Единственный экран карты - primary её DRM-устройства;
                   коннектор возвращаем с маски второй головки на crtc 0. */
                nvidia_register_vram_fb(card->drm, o->timing.width,
                                        o->timing.height,
                                        o->timing.width * 4, NV_VRAM_FIRST,
                                        true, true);
                nv_fix_cold_connector(card, o);
            }
            klog_loginfo("[nvidia] внешний монитор %s %ux%u (холодная головка 0)\n\r",
                         o->name[0] ? o->name : "?", r.width, r.height);
            return r;
        }
    }
    volatile uint8_t *mem =
        (volatile uint8_t *)nvidia_vram_map(card, NV_VRAM_SECOND, bytes, true);
    uint32_t first_view = nvidia_reg_read(card->bar0, NV_HEAD_ARM + NV_HEAD_VIEW_OUT);
    uint32_t first_w = first_view & 0xFFFF, first_h = first_view >> 16;
    volatile uint8_t *first_mem = (volatile uint8_t *)nvidia_vram_map(
        card, NV_VRAM_FIRST, (uint64_t)first_w * first_h * 4, true);
    if (!mem || !first_mem || nvidia_is_bad_read(first_view) || !first_w ||
        !first_h) {
        r.problem = "кадр не отобразился";
        return r;
    }
    nv_fill_black(first_mem, first_w, first_h);
    r.problem = nv_light_up(card, &display, o, mem, log);
    if (r.problem)
        nv_log_channel_error(card, log);
    nvidia_gsp_restore_bar1(card, log);
    nvidia_gsp_drain_messages(log);
    if (r.problem)
        return r;
    nv_d.lit = true;
    r.ok = true;
    nvidia_gsp_keep_draining();
    r.width = o->timing.width;
    r.height = o->timing.height;
    nvidia_gsp_log_value(log, "головка 1 после, растр",
                         nvidia_reg_read(card->bar0, NV_HEAD_ARM + 0x400 + 0x64));
    nvidia_gsp_log_value(log, "SOR 0 после", nvidia_reg_read(card->bar0, NV_SOR_ARM));
    const struct nvidia_gsp_output *lit = nv_active_output(&display);
    nv_d.card = *card;
    uint32_t first_millihz = nv_head_milli_hz(card, NV_HEAD_ACTIVE);
    uint32_t second_millihz = nv_head_milli_hz(card, NV_HEAD_SECOND);
    nvidia_gsp_log_value(log, "частота 1, мГц", first_millihz);
    nvidia_gsp_log_value(log, "частота 2, мГц", second_millihz);
    volatile uint8_t *first_spare = (volatile uint8_t *)nvidia_vram_map(
        card, NV_VRAM_FIRST_SPARE, (uint64_t)first_w * first_h * 4, true);
    volatile uint8_t *second_spare =
        (volatile uint8_t *)nvidia_vram_map(card, NV_VRAM_SECOND_SPARE, bytes,
                                            true);
    nvidia_ce_register_frame(first_mem, NV_VRAM_FIRST,
                             (uint64_t)first_w * first_h * 4);
    if (first_spare)
        nvidia_ce_register_frame(first_spare, NV_VRAM_FIRST_SPARE,
                                 (uint64_t)first_w * first_h * 4);
    nvidia_ce_register_frame(mem, NV_VRAM_SECOND, bytes);
    if (second_spare)
        nvidia_ce_register_frame(second_spare, NV_VRAM_SECOND_SPARE, bytes);
    /* Экспорт экранов для WM (CardBlit-цели). */
    nv_d.second_mem = (volatile uint8_t *)mem;
    nv_d.second_w = o->timing.width;
    nv_d.second_h = o->timing.height;
    nv_d.first_mem = first_mem;
    nv_d.first_w = first_w;
    nv_d.first_h = first_h;
    if (card->drm) {
        // Второй экран — обычное кадровое устройство из видеопамяти; первый
        // остаётся primary simplefb, его кадр Limine карта и так показывает.
        nvidia_register_vram_fb(card->drm, o->timing.width, o->timing.height,
                                o->timing.width * 4, NV_VRAM_SECOND, true,
                                false);
    }
    klog_loginfo("[nvidia] второй монитор %ux%u\n\r", r.width, r.height);
    (void)lit;
    return r;
}
