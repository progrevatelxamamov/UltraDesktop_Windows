// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
// Первый канал GPFIFO на копировщике. Порядок как у nouveau с GSP:
//   1. таблицы страниц в видеопамяти, окно 2 МБ: GPFIFO, команды и семафоры;
//   2. VASPACE «внешний», SET_PAGE_DIRECTORY отдаёт GSP корень моих таблиц;
//   3. блок экземпляра и USERD в видеопамяти, буфер методов в системной;
//   4. канал c56f на COPY2, BIND, SCHEDULE;
//   5. в GPFIFO кусок из двух семафоров, GP_PUT, звонок. Если оба числа дошли
//      (в системную память и в видеопамять), канал живой.
// Повторный запуск канал не пересоздаёт, а гоняет ту же проверку с новым числом.
// А ещё здесь копировщик за работой («gpu ce»): заливка в видеопамять, копия из
// системной памяти туда и обратно, замер кадра процессором против копировщика.
#include <drv/nvidia.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <scheduler/scheduler.h>
#include <string.h>
#include <klog.h>

// Разметка NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS (драйвер 570.144):
// запись 100 байт, в ответе до 32 записей, заголовок 12 байт.
#define NV_FIFO_ENTRY_SIZE 100u
#define NV_FIFO_PAGE_ENTRIES 32u
#define NV_FIFO_HEADER 12u
#define NV_FIFO_PBDMA_AT (16u * 4)
#define NV_FIFO_COUNT_AT (NV_FIFO_PBDMA_AT + 2u * 4 * 2)
#define NV_FIFO_NAME_AT (NV_FIFO_COUNT_AT + 4)
#define NV_FIFO_PARAMS_CAP 3212u

static uint32_t nv_fifo_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

// Разбор одной страницы ответа. Чужим числам не верю: записей не больше 32 и не больше cap.
struct nvidia_fifo_page nvidia_fifo_parse_page(const uint8_t *params,
                                               uint32_t size, uint32_t base,
                                               struct nvidia_fifo_engine *out,
                                               int cap)
{
    struct nvidia_fifo_page page;
    memset(&page, 0, sizeof(page));
    if (size < NV_FIFO_HEADER)
        return page;
    uint32_t n = nv_fifo_get32(params + 4);
    page.more = params[8] != 0;
    if (n > NV_FIFO_PAGE_ENTRIES)
        n = NV_FIFO_PAGE_ENTRIES;
    for (uint32_t i = 0; i < n && page.count < cap; ++i) {
        uint32_t at = NV_FIFO_HEADER + i * NV_FIFO_ENTRY_SIZE;
        if (at + NV_FIFO_ENTRY_SIZE > size)
            break;
        const uint8_t *e = params + at;
        struct nvidia_fifo_engine *f = &out[page.count++];
        memset(f, 0, sizeof(*f));
        for (int k = 0; k < NVIDIA_FIFO_ENGINE_DATA; ++k)
            f->data[k] = nv_fifo_get32(e + 4 * k);
        for (int k = 0; k < NVIDIA_FIFO_MAX_PBDMA; ++k)
            f->pbdma[k] = nv_fifo_get32(e + NV_FIFO_PBDMA_AT + 4 * k);
        f->pbdmas = nv_fifo_get32(e + NV_FIFO_COUNT_AT);
        if (f->pbdmas > NVIDIA_FIFO_MAX_PBDMA)
            f->pbdmas = NVIDIA_FIFO_MAX_PBDMA;
        int k = 0;
        for (; k < NVIDIA_FIFO_NAME_LEN && e[NV_FIFO_NAME_AT + k]; ++k)
            f->name[k] = (char)e[NV_FIFO_NAME_AT + k];
        f->name[k] = 0;
    }
    page.next = base + n;
    // Пустая страница с bMore зациклила бы опрос: дальше не спрашиваю.
    if (!n)
        page.more = false;
    return page;
}

// Классы и команды RM.
#define NV_CLASS_VASPACE 0x90f1u
#define NV_CLASS_CHANNEL_GPFIFO 0xc56fu
#define NV_CLASS_COPY 0xc7b5u
#define NV_CTRL_SET_PAGE_DIRECTORY 0x801813u
#define NV_CTRL_UNSET_PAGE_DIRECTORY 0x801814u
#define NV_CTRL_CE_METHOD_BUFFER_SIZE 0x20802a08u
#define NV_CTRL_CHANNEL_BIND 0xa06f0104u
#define NV_CTRL_CHANNEL_SCHEDULE 0xa06f0103u
#define NV_ENGINE_COPY0 0x9u
#define NV_ENGINE_COPY2 0xBu
// Индексы в engineData таблицы движков (ENGINE_INFO_TYPE_*).
#define NV_ENGINE_DATA_RM_TYPE 2
#define NV_ENGINE_DATA_RUNLIST 3
#define NV_ENGINE_DATA_CHRAM 14
// Размеры параметров, сверены с заголовками nouveau.
#define NV_VASPACE_PARAMS_SIZE 48u
#define NV_SET_PD_PARAMS_SIZE 32u
#define NV_GPFIFO_CHANNEL_PARAMS_SIZE 368u
#define NV_BIND_PARAMS_SIZE 4u
#define NV_SCHEDULE_PARAMS_SIZE 2u
// Видеопамять под канал: внутри области дисплея, между таблицами LUT и вторым кадром
// пусто 15 МБ. BAR1 туда точно достаёт.
#define NV_PT_PAGE 0x1000ull
#define NV_VRAM_CHAN 0x40400000ull
#define NV_VRAM_TABLES NV_VRAM_CHAN
#define NV_VRAM_INST (NV_VRAM_CHAN + 5 * NV_PT_PAGE)
#define NV_VRAM_USERD (NV_VRAM_CHAN + 6 * NV_PT_PAGE)
#define NV_VRAM_SEM (NV_VRAM_CHAN + 7 * NV_PT_PAGE)
#define NV_VRAM_CHAN_BYTES (8 * NV_PT_PAGE)
// Окно адресов карты: страница 0 GPFIFO, 1 команды, 2 семафор в системной памяти,
// 3 семафор в видеопамяти.
#define NV_VA_BASE 0x200000ull
#define NV_VA_GPFIFO NV_VA_BASE
#define NV_VA_PUSH (NV_VA_BASE + 0x1000)
#define NV_VA_SEM_SYS (NV_VA_BASE + 0x2000)
#define NV_VA_SEM_VRAM (NV_VA_BASE + 0x3000)
#define NV_GPFIFO_ENTRIES (NV_PT_PAGE / 8)
#define NV_SYS_PAGES 3
#define NV_RM_VASPACE 0xCE0A0000u
#define NV_RM_CHAN 0xCE0C0000u
#define NV_RM_COPY 0xCE0B0000u
// Семафор chanRun лежит в той же странице, но не там, где проверочный.
#define NV_RUN_SEM 0x100u
#define NV_SPIN_MS 2ull
#define NV_SPIN_LIMIT 2000000ull
#define NV_FIRST_CHID 1u
#define NV_LAST_CHID 4u
#define NV_CHAN_WAIT_MS 1000
#define NV_PD3_ENTRIES 4u
#define NV_VA_LIMIT (1ull << 49)
#define NV_DOORBELL_REG 0xBB0090u
#define NV_USERD_GP_GET 0x88u
#define NV_USERD_GP_PUT 0x8Cu
#define NV_INST_SIZE 0x1000u
#define NV_USERD_SIZE 0x200u
#define NV_RAMFC_SIZE 0x200u
#define NV_MEM_SYS 1u
#define NV_MEM_VRAM 2u
#define NV_CHID_PER_USERD 8u

static void nv_chan_put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (i * 8));
}

static void nv_chan_put64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        p[i] = (uint8_t)(v >> (i * 8));
}

static void nv_log_line(nvidia_log_fn log, const char *s)
{
    if (log)
        log(s);
}

// Куда смотрит запись: видеопамять или системная.
#define NV_APER_VRAM 0
#define NV_APER_SYS 1

static uint64_t nv_gpu_pte(uint64_t phys, int aper)
{
    uint64_t v = (phys >> 4) | 1; // VALID
    if (aper == NV_APER_SYS)
        v |= 2ull << 1 | 1ull << 3; // SYS_COH и VOL: процессор видит запись сразу
    return v;
}

static uint64_t nv_gpu_pde(uint64_t phys, int aper)
{
    uint64_t v = phys >> 4;
    v |= aper == NV_APER_VRAM ? 1ull << 1 : (2ull << 1 | 1ull << 3);
    return v;
}

struct nv_va_index {
    uint32_t pd3, pd2, pd1, pd0, pt;
};

static struct nv_va_index nv_va_index(uint64_t va)
{
    struct nv_va_index x;
    x.pd3 = (uint32_t)(va >> 47) & 3;
    x.pd2 = (uint32_t)(va >> 38) & 511;
    x.pd1 = (uint32_t)(va >> 29) & 511;
    x.pd0 = (uint32_t)(va >> 21) & 255;
    x.pt = (uint32_t)(va >> 12) & 511;
    return x;
}

struct nv_chan_page {
    uint64_t phys;
    int aper;
};

static uint8_t nv_pd3[NV_PT_PAGE], nv_pd2[NV_PT_PAGE], nv_pd1[NV_PT_PAGE],
    nv_pd0[NV_PT_PAGE], nv_pt[NV_PT_PAGE];

// Пять страниц таблиц подряд в видеопамяти: PD3, PD2, PD1, PD0, PT.
// base — адрес PD3 в видеопамяти, остальные идут за ним по 4 КБ.
static bool nv_build_tables(uint64_t base, uint64_t va,
                            const struct nv_chan_page *pages, int count)
{
    if (va & 0x1FFFFF || count < 0 || count > 512)
        return false;
    memset(nv_pd3, 0, sizeof(nv_pd3));
    memset(nv_pd2, 0, sizeof(nv_pd2));
    memset(nv_pd1, 0, sizeof(nv_pd1));
    memset(nv_pd0, 0, sizeof(nv_pd0));
    memset(nv_pt, 0, sizeof(nv_pt));
    struct nv_va_index x = nv_va_index(va);
    nv_chan_put64(nv_pd3 + x.pd3 * 8, nv_gpu_pde(base + 1 * NV_PT_PAGE, NV_APER_VRAM));
    nv_chan_put64(nv_pd2 + x.pd2 * 8, nv_gpu_pde(base + 2 * NV_PT_PAGE, NV_APER_VRAM));
    nv_chan_put64(nv_pd1 + x.pd1 * 8, nv_gpu_pde(base + 3 * NV_PT_PAGE, NV_APER_VRAM));
    // Большой таблицы нет, первые 8 байт пустые; малая во вторых.
    nv_chan_put64(nv_pd0 + x.pd0 * 16 + 8,
                  nv_gpu_pde(base + 4 * NV_PT_PAGE, NV_APER_VRAM));
    for (int i = 0; i < count; ++i)
        nv_chan_put64(nv_pt + i * 8, nv_gpu_pte(pages[i].phys, pages[i].aper));
    return true;
}

// Блок экземпляра канала: корень таблиц и предел адресов (gp100 + gv100 у nouveau).
static void nv_inst_join(uint8_t *inst, uint64_t pd3)
{
    uint64_t base = 1ull << 10 | 1ull << 11 | pd3; // VER2, большие страницы 64 КБ, видеопамять
    nv_chan_put64(inst + 0x200, base);
    nv_chan_put64(inst + 0x208, NV_VA_LIMIT - 1);
    nv_chan_put32(inst + 0x21c, 0);
    for (int i = 0; i < 64; ++i) {
        uint32_t lo = i ? 1 : (uint32_t)base, hi = i ? 1 : (uint32_t)(base >> 32);
        nv_chan_put32(inst + 0x2a0 + i * 0x10, lo);
        nv_chan_put32(inst + 0x2a4 + i * 0x10, hi);
        nv_chan_put32(inst + 0x2a8 + i * 0x10, 0);
    }
    nv_chan_put32(inst + 0x298, 1);
    nv_chan_put32(inst + 0x29c, 0);
}

static void nv_build_vaspace_params(uint8_t *out)
{
    memset(out, 0, NV_VASPACE_PARAMS_SIZE);
    nv_chan_put32(out + 4, 1u << 3); // IS_EXTERNALLY_OWNED, index 0 = новое пространство
}

static void nv_build_set_page_directory(uint8_t *out, uint64_t pd3,
                                        uint32_t h_vaspace)
{
    memset(out, 0, NV_SET_PD_PARAMS_SIZE);
    nv_chan_put64(out, pd3);
    nv_chan_put32(out + 8, NV_PD3_ENTRIES);
    nv_chan_put32(out + 12, 0); // APERTURE_VIDMEM
    nv_chan_put32(out + 16, h_vaspace);
}

static uint32_t nv_channel_flags(uint32_t chid)
{
    uint32_t f = 0;
    f |= 1u << 5;                                       // PRIVILEGED_CHANNEL
    f |= (chid % NV_CHID_PER_USERD) << 8;               // USERD_INDEX_VALUE
    f |= (chid / NV_CHID_PER_USERD & 0x1FF) << 12;      // USERD_INDEX_PAGE_VALUE
    f |= 1u << 21;                                      // USERD_INDEX_PAGE_FIXED
    return f;
}

static void nv_put_mem_desc(uint8_t *p, uint64_t base, uint64_t size,
                            uint32_t space, uint32_t cache)
{
    nv_chan_put64(p, base);
    nv_chan_put64(p + 8, size);
    nv_chan_put32(p + 16, space);
    nv_chan_put32(p + 20, cache);
}

struct nv_chan_setup_params {
    uint64_t gpfifo_va;
    uint32_t gpfifo_entries;
    uint32_t chid;
    uint32_t h_vaspace;
    uint32_t engine_type;
    uint64_t inst, userd;      // видеопамять
    uint64_t mthdbuf;          // системная
    uint32_t mthdbuf_size;
};

static void nv_build_channel_params(uint8_t *out,
                                    const struct nv_chan_setup_params *s)
{
    memset(out, 0, NV_GPFIFO_CHANNEL_PARAMS_SIZE);
    nv_chan_put64(out + 8, s->gpfifo_va);
    nv_chan_put32(out + 16, s->gpfifo_entries);
    nv_chan_put32(out + 20, nv_channel_flags(s->chid));
    nv_chan_put32(out + 28, s->h_vaspace);
    nv_chan_put32(out + 128, s->engine_type);
    nv_put_mem_desc(out + 144, s->inst, NV_INST_SIZE, NV_MEM_VRAM, 1);
    nv_put_mem_desc(out + 168, s->userd, NV_USERD_SIZE, NV_MEM_VRAM, 1);
    nv_put_mem_desc(out + 192, s->inst, NV_RAMFC_SIZE, NV_MEM_VRAM, 1);
    nv_put_mem_desc(out + 216, s->mthdbuf, s->mthdbuf_size, NV_MEM_SYS, 0);
    nv_chan_put32(out + 244, 1 | 1u << 2 | 1u << 4); // ADMIN, без уведомлений об ошибках и ECC
}

// Запись GPFIFO: адрес куска команд и его длина в словах.
static void nv_gp_entry(uint8_t *out, uint64_t va, uint32_t bytes)
{
    nv_chan_put32(out, (uint32_t)va);
    nv_chan_put32(out + 4, (uint32_t)(va >> 32) | (bytes / 4) << 10);
}

// Заголовок метода с автоувеличением адреса (SEC_OP INC_METHOD).
static uint32_t nv_method_header(uint32_t method, uint32_t count,
                                 uint32_t subc)
{
    return 1u << 29 | (count & 0x1FFF) << 16 | (subc & 7) << 13 |
           (method >> 2 & 0xFFF);
}

#define NV_SEM_ADDR_LO 0x5Cu
#define NV_SEM_EXECUTE 0x6Cu
#define NV_SEM_RELEASE_WORDS 6

// Хост пишет payload по адресу va: так видно, что канал дошёл до этого места. С wfi
// хост сперва ждёт, пока движок (копировщик) доделает всё, что ему дали раньше.
static int nv_push_sem_release(uint32_t *out, uint64_t va, uint32_t payload,
                               bool wfi)
{
    out[0] = nv_method_header(NV_SEM_ADDR_LO, 3, 0);
    out[1] = (uint32_t)va;
    out[2] = (uint32_t)(va >> 32) & 0xFF;
    out[3] = payload;
    out[4] = nv_method_header(NV_SEM_EXECUTE, 1, 0);
    out[5] = 1 | (wfi ? 1u << 20 : 0); // RELEASE, 32 бита, без метки времени
    return NV_SEM_RELEASE_WORDS;
}

// Копировщик c7b5 (методы как у a0b5 в nouveau). Живёт на подканале 4, адреса беру
// физические: видеопамять по смещению, системную по физическому адресу.
#define NV_CE_SUBC 4u
#define NV_CE_SET_SRC_PHYS 0x260u
#define NV_CE_LAUNCH 0x300u
#define NV_CE_OFFSET_IN 0x400u
#define NV_CE_OFFSET_OUT 0x408u
#define NV_CE_REMAP_CONST_A 0x700u
#define NV_CE_PHYS_VRAM 0u
#define NV_CE_PHYS_SYS 1u
#define NV_CE_LAUNCH_BASE (2 | 1u << 2 | 1u << 7 | 1u << 8) // без конвейера, сброс, построчная раскладка
#define NV_CE_LAUNCH_MULTI (1u << 9)
#define NV_CE_LAUNCH_REMAP (1u << 10)
#define NV_CE_LAUNCH_SRC_PHYS (1u << 12)
#define NV_CE_LAUNCH_DST_PHYS (1u << 13)
#define NV_CE_OBJECT_WORDS 2
#define NV_CE_COPY_WORDS 14
#define NV_CE_FILL_WORDS 15
#define NV_CE_PARAMS_SIZE 8u

static void nv_build_copy_params(uint8_t *out, uint32_t engine)
{
    nv_chan_put32(out, 1);
    nv_chan_put32(out + 4, engine);
}

static int nv_ce_set_object(uint32_t *out)
{
    out[0] = nv_method_header(0, 1, NV_CE_SUBC);
    out[1] = NV_CLASS_COPY;
    return NV_CE_OBJECT_WORDS;
}

// virt: addr — адрес в окне карты (через мои таблицы страниц), иначе физический.
struct nv_ce_surface {
    uint64_t addr;
    bool sys;
    uint32_t pitch;
    bool virt;
};

static uint32_t nv_ce_launch(const struct nv_ce_surface *src,
                             const struct nv_ce_surface *dst, uint32_t rows,
                             bool remap)
{
    uint32_t v = NV_CE_LAUNCH_BASE | (rows > 1 ? NV_CE_LAUNCH_MULTI : 0) |
                 (remap ? NV_CE_LAUNCH_REMAP : 0);
    if (src && !src->virt)
        v |= NV_CE_LAUNCH_SRC_PHYS;
    if (!dst->virt)
        v |= NV_CE_LAUNCH_DST_PHYS;
    return v;
}

static int nv_ce_copy(uint32_t *out, const struct nv_ce_surface *src,
                      const struct nv_ce_surface *dst, uint32_t row_bytes,
                      uint32_t rows)
{
    out[0] = nv_method_header(NV_CE_SET_SRC_PHYS, 2, NV_CE_SUBC);
    out[1] = src->sys ? NV_CE_PHYS_SYS : NV_CE_PHYS_VRAM;
    out[2] = dst->sys ? NV_CE_PHYS_SYS : NV_CE_PHYS_VRAM;
    out[3] = nv_method_header(NV_CE_OFFSET_IN, 8, NV_CE_SUBC);
    out[4] = (uint32_t)(src->addr >> 32) & 0xFF;
    out[5] = (uint32_t)src->addr;
    out[6] = (uint32_t)(dst->addr >> 32) & 0xFF;
    out[7] = (uint32_t)dst->addr;
    out[8] = src->pitch;
    out[9] = dst->pitch;
    out[10] = row_bytes;
    out[11] = rows;
    out[12] = nv_method_header(NV_CE_LAUNCH, 1, NV_CE_SUBC);
    out[13] = nv_ce_launch(src, dst, rows, false);
    return NV_CE_COPY_WORDS;
}

static int nv_ce_fill(uint32_t *out, const struct nv_ce_surface *dst,
                      uint32_t width, uint32_t rows, uint32_t color)
{
    out[0] = nv_method_header(NV_CE_SET_SRC_PHYS + 4, 1, NV_CE_SUBC);
    out[1] = dst->sys ? NV_CE_PHYS_SYS : NV_CE_PHYS_VRAM;
    out[2] = nv_method_header(NV_CE_REMAP_CONST_A, 3, NV_CE_SUBC);
    out[3] = color;
    out[4] = 0;
    out[5] = 4 | 3u << 16; // DST_X = CONST_A, компонент 4 байта, один компонент
    out[6] = nv_method_header(NV_CE_OFFSET_OUT, 6, NV_CE_SUBC);
    out[7] = (uint32_t)(dst->addr >> 32) & 0xFF;
    out[8] = (uint32_t)dst->addr;
    out[9] = dst->pitch; // PITCH_IN: источника нет, но в многострочном режиме
    out[10] = dst->pitch; // нулевой шаг копировщик считает ошибкой (Xid 0x29 на 4060)
    out[11] = width;      // с подменой длина в точках, а не в байтах
    out[12] = rows;
    out[13] = nv_method_header(NV_CE_LAUNCH, 1, NV_CE_SUBC);
    out[14] = nv_ce_launch(NULL, dst, rows, true);
    return NV_CE_FILL_WORDS;
}

static uint32_t nv_doorbell_token(uint32_t runlist, uint32_t chid)
{
    return runlist << 16 | chid;
}

struct nv_chan {
    bool ready, vaspace, pd, chan, copy, stuck;
    uint32_t chid, runlist, chram, put, serial, engine;
    uint64_t bar0;
    uint64_t sys_phys, mthd_phys;
    uint32_t mthd_pages;
    volatile uint8_t *sys;  // GPFIFO, команды, семафор
    volatile uint8_t *vram; // таблицы, экземпляр, USERD, семафор
};

static struct nv_chan nv_c;

static volatile bool nv_chan_busy = false;

static void nv_chan_lock(void)
{
    while (__atomic_exchange_n(&nv_chan_busy, true, __ATOMIC_ACQUIRE))
        sched_yield();
}

static void nv_chan_unlock(void)
{
    __atomic_store_n(&nv_chan_busy, false, __ATOMIC_RELEASE);
}

static void nv_vram_zero(volatile uint8_t *p, uint64_t bytes)
{
    volatile uint32_t *w = (volatile uint32_t *)(void *)p;
    for (uint64_t i = 0; i < bytes / 4; ++i)
        w[i] = 0;
}

static void nv_vram_put(volatile uint8_t *to, const uint8_t *from,
                        uint32_t bytes)
{
    volatile uint32_t *w = (volatile uint32_t *)(void *)to;
    for (uint32_t i = 0; i < bytes / 4; ++i)
        w[i] = (uint32_t)from[i * 4] | (uint32_t)from[i * 4 + 1] << 8 |
               (uint32_t)from[i * 4 + 2] << 16 |
               (uint32_t)from[i * 4 + 3] << 24;
}

static uint32_t nv_rd32(volatile uint8_t *p, uint64_t off)
{
    return *(volatile uint32_t *)(void *)(p + off);
}

static void nv_wr32(volatile uint8_t *p, uint64_t off, uint32_t v)
{
    *(volatile uint32_t *)(void *)(p + off) = v;
}

// Какой копировщик брать: COPY2, как в плане; если его нет, первый попавшийся COPY.
static bool nv_find_copy(const struct nvidia_card *card, uint32_t *runlist,
                         uint32_t *chram, uint32_t *engine, nvidia_log_fn log)
{
    const int MAX = 64;
    static struct nvidia_fifo_engine list[64];
    const char *problem = NULL;
    int n = nvidia_gsp_engines(card, list, MAX, &problem, log);
    if (problem) {
        nv_log_line(log, problem);
        return false;
    }
    int pick = -1;
    for (int i = 0; i < n; ++i) {
        uint32_t t = list[i].data[NV_ENGINE_DATA_RM_TYPE];
        if (t == NV_ENGINE_COPY2) {
            pick = i;
            break;
        }
        if (pick < 0 && t >= NV_ENGINE_COPY0 && t < NV_ENGINE_COPY0 + 10)
            pick = i;
    }
    if (pick < 0) {
        nv_log_line(log, "копировщика в таблице движков нет");
        return false;
    }
    *engine = list[pick].data[NV_ENGINE_DATA_RM_TYPE];
    *runlist = list[pick].data[NV_ENGINE_DATA_RUNLIST];
    *chram = list[pick].data[NV_ENGINE_DATA_CHRAM];
    nvidia_gsp_log_value(log, "копировщик, тип RM", *engine);
    nvidia_gsp_log_value(log, "runlist", *runlist);
    nvidia_gsp_log_value(log, "память каналов (CHRAM)", *chram);
    return true;
}

static const char *nv_chan_control(const struct nvidia_card *card,
                                   uint32_t object, uint32_t command,
                                   uint8_t *p, uint32_t size, nvidia_log_fn log)
{
    uint32_t status = 0;
    const char *err = nvidia_gsp_rm_control(card, NV_RM_CLIENT, object,
                                            command, p, size, &status, log);
    if (err)
        return err;
    return status ? "GSP отказал в команде" : NULL;
}

// Всё, что успели завести, обратно: иначе повторный запуск упрётся в занятые хэндлы.
static void nv_teardown(const struct nvidia_card *card, nvidia_log_fn log)
{
    if (nv_c.copy)
        nvidia_gsp_rm_free(card, NV_RM_COPY, log);
    if (nv_c.chan)
        nvidia_gsp_rm_free(card, NV_RM_CHAN, log);
    if (nv_c.pd) {
        uint8_t p[8];
        memset(p, 0, sizeof(p));
        nv_chan_put32(p, NV_RM_VASPACE);
        nv_chan_control(card, NV_RM_DEVICE, NV_CTRL_UNSET_PAGE_DIRECTORY, p,
                        sizeof(p), log);
    }
    if (nv_c.vaspace)
        nvidia_gsp_rm_free(card, NV_RM_VASPACE, log);
    nv_c.copy = nv_c.chan = nv_c.pd = nv_c.vaspace = nv_c.ready = false;
}

static const char *nv_chan_memory(nvidia_log_fn log)
{
    if (!nv_c.sys_phys) {
        nv_c.sys_phys = nvidia_alloc_below(NV_SYS_PAGES, 1ull << 32);
        if (!nv_c.sys_phys)
            return "нет системной памяти под GPFIFO";
        nv_c.sys = (volatile uint8_t *)(uintptr_t)(nv_c.sys_phys +
                                                   pmm_get_hhdmoffset());
    }
    for (uint32_t i = 0; i < NV_SYS_PAGES * NV_PT_PAGE; ++i)
        nv_c.sys[i] = 0;
    nvidia_gsp_log_value(log, "системная память канала", nv_c.sys_phys);
    return NULL;
}

static const char *nv_chan_tables(const struct nvidia_card *card)
{
    if (!nv_c.vram)
        nv_c.vram = (volatile uint8_t *)nvidia_vram_map(card, NV_VRAM_CHAN,
                                                        NV_VRAM_CHAN_BYTES,
                                                        false);
    if (!nv_c.vram)
        return "видеопамять канала не отобразилась";
    nv_vram_zero(nv_c.vram, NV_VRAM_CHAN_BYTES);
    struct nv_chan_page pages[4] = {
        {nv_c.sys_phys, NV_APER_SYS},
        {nv_c.sys_phys + NV_PT_PAGE, NV_APER_SYS},
        {nv_c.sys_phys + 2 * NV_PT_PAGE, NV_APER_SYS},
        {NV_VRAM_SEM, NV_APER_VRAM},
    };
    if (!nv_build_tables(NV_VRAM_TABLES, NV_VA_BASE, pages, 4))
        return "таблицы страниц не собрались";
    nv_vram_put(nv_c.vram + 0 * NV_PT_PAGE, nv_pd3, NV_PT_PAGE);
    nv_vram_put(nv_c.vram + 1 * NV_PT_PAGE, nv_pd2, NV_PT_PAGE);
    nv_vram_put(nv_c.vram + 2 * NV_PT_PAGE, nv_pd1, NV_PT_PAGE);
    nv_vram_put(nv_c.vram + 3 * NV_PT_PAGE, nv_pd0, NV_PT_PAGE);
    nv_vram_put(nv_c.vram + 4 * NV_PT_PAGE, nv_pt, NV_PT_PAGE);
    static uint8_t inst[NV_INST_SIZE];
    memset(inst, 0, sizeof(inst));
    nv_inst_join(inst, NV_VRAM_TABLES);
    nv_vram_put(nv_c.vram + 5 * NV_PT_PAGE, inst, NV_INST_SIZE);
    // Проверка, что BAR1 правда пишет туда, куда я думаю.
    if (nv_rd32(nv_c.vram, 4 * NV_PT_PAGE) !=
        (uint32_t)nv_gpu_pte(nv_c.sys_phys, NV_APER_SYS))
        return "таблица страниц не читается обратно через BAR1";
    return NULL;
}

static const char *nv_chan_vaspace(const struct nvidia_card *card,
                                   nvidia_log_fn log)
{
    uint8_t v[NV_VASPACE_PARAMS_SIZE];
    nv_build_vaspace_params(v);
    const char *err = nvidia_gsp_rm_alloc(card, NV_RM_DEVICE, NV_RM_VASPACE,
                                          NV_CLASS_VASPACE, v, sizeof(v), log);
    if (err) {
        nv_log_line(log, "подсказка: устройство RM заводит дисплей, сначала gpu outputs");
        return err;
    }
    nv_c.vaspace = true;
    nv_log_line(log, "VASPACE заведён");
    uint8_t p[NV_SET_PD_PARAMS_SIZE];
    nv_build_set_page_directory(p, NV_VRAM_TABLES, NV_RM_VASPACE);
    err = nv_chan_control(card, NV_RM_DEVICE, NV_CTRL_SET_PAGE_DIRECTORY, p,
                          sizeof(p), log);
    if (err)
        return err;
    nv_c.pd = true;
    nv_log_line(log, "корень таблиц отдан GSP");
    return NULL;
}

static const char *nv_chan_method_buffer(const struct nvidia_card *card,
                                         nvidia_log_fn log)
{
    if (nv_c.mthd_phys)
        return NULL;
    uint8_t p[4];
    memset(p, 0, sizeof(p));
    struct nvidia_gsp_handles in = nvidia_gsp_internal_handles();
    uint32_t status = 0;
    const char *err = nvidia_gsp_rm_control(card, in.client, in.subdevice,
                                            NV_CTRL_CE_METHOD_BUFFER_SIZE, p,
                                            sizeof(p), &status, log);
    if (err)
        return err;
    if (status)
        return "GSP не сказал размер буфера методов";
    uint32_t size = (uint32_t)p[0] | (uint32_t)p[1] << 8 |
                    (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    nvidia_gsp_log_value(log, "буфер методов, байт", size);
    nv_c.mthd_pages = (uint32_t)((size + NV_PT_PAGE - 1) / NV_PT_PAGE);
    if (!nv_c.mthd_pages)
        nv_c.mthd_pages = 1;
    nv_c.mthd_phys = nvidia_alloc_below(nv_c.mthd_pages, 1ull << 32);
    if (!nv_c.mthd_phys)
        return "нет памяти под буфер методов";
    memset((void *)(uintptr_t)(nv_c.mthd_phys + pmm_get_hhdmoffset()), 0,
           (size_t)nv_c.mthd_pages * NV_PT_PAGE);
    return NULL;
}

static const char *nv_chan_create(const struct nvidia_card *card,
                                  uint32_t engine, nvidia_log_fn log)
{
    static uint8_t params[NV_GPFIFO_CHANNEL_PARAMS_SIZE];
    struct nv_chan_setup_params s;
    memset(&s, 0, sizeof(s));
    s.gpfifo_va = NV_VA_GPFIFO;
    s.gpfifo_entries = NV_GPFIFO_ENTRIES;
    s.h_vaspace = NV_RM_VASPACE;
    s.engine_type = engine;
    s.inst = NV_VRAM_INST;
    s.userd = NV_VRAM_USERD;
    s.mthdbuf = nv_c.mthd_phys;
    s.mthdbuf_size = nv_c.mthd_pages * NV_PT_PAGE;
    // Номер канала GSP берёт из флагов USERD. Занят — пробую следующий.
    const char *last = NULL;
    for (uint32_t chid = NV_FIRST_CHID; chid <= NV_LAST_CHID; ++chid) {
        s.chid = chid;
        nv_build_channel_params(params, &s);
        last = nvidia_gsp_rm_alloc(card, NV_RM_DEVICE, NV_RM_CHAN,
                                   NV_CLASS_CHANNEL_GPFIFO, params,
                                   sizeof(params), log);
        if (!last) {
            nv_c.chid = chid;
            nv_c.chan = true;
            break;
        }
        nvidia_gsp_log_value(log, "канал не завёлся с номером", chid);
    }
    if (!nv_c.chan)
        return last;
    nvidia_gsp_log_value(log, "канал заведён, номер", nv_c.chid);
    uint8_t bind[NV_BIND_PARAMS_SIZE];
    memset(bind, 0, sizeof(bind));
    nv_chan_put32(bind, engine);
    const char *err = nv_chan_control(card, NV_RM_CHAN, NV_CTRL_CHANNEL_BIND,
                                      bind, sizeof(bind), log);
    if (err)
        return err;
    nv_log_line(log, "канал привязан к копировщику");
    uint8_t sched[NV_SCHEDULE_PARAMS_SIZE] = {1, 0};
    err = nv_chan_control(card, NV_RM_CHAN, NV_CTRL_CHANNEL_SCHEDULE, sched,
                          sizeof(sched), log);
    if (err)
        return err;
    nv_log_line(log, "канал в расписании");
    return NULL;
}

static const char *nv_chan_setup(const struct nvidia_card *card,
                                 nvidia_log_fn log)
{
    uint32_t engine = 0;
    if (!nv_find_copy(card, &nv_c.runlist, &nv_c.chram, &engine, log))
        return "копировщик не найден";
    nv_c.engine = engine;
    nv_c.put = 0;
    const char *err = nv_chan_memory(log);
    if (err)
        return err;
    err = nv_chan_tables(card);
    if (err)
        return err;
    nv_log_line(log, "таблицы страниц, блок экземпляра и USERD в видеопамяти");
    err = nv_chan_method_buffer(card, log);
    if (err)
        return err;
    err = nv_chan_vaspace(card, log);
    if (err)
        return err;
    err = nv_chan_create(card, engine, log);
    if (err)
        return err;
    nv_c.ready = true;
    return NULL;
}

static void nv_log_channel_state(const struct nvidia_card *card,
                                 nvidia_log_fn log)
{
    nvidia_gsp_log_value(log, "USERD GP_GET",
                         nv_rd32(nv_c.vram, 6 * NV_PT_PAGE + NV_USERD_GP_GET));
    nvidia_gsp_log_value(log, "USERD GP_PUT",
                         nv_rd32(nv_c.vram, 6 * NV_PT_PAGE + NV_USERD_GP_PUT));
    if (nv_c.chram)
        nvidia_gsp_log_value(log, "CHRAM канала",
                             nvidia_reg_read(card->bar0,
                                             nv_c.chram + nv_c.chid * 4));
}

// Канал один на всех (проверки из терминала и вывод кадра), команды по очереди.
// Отправить кусок команд и позвонить. Вызывать под замком.
static void nv_kick_words(const uint32_t *words, int n)
{
    volatile uint32_t *push =
        (volatile uint32_t *)(void *)(nv_c.sys + NV_PT_PAGE);
    for (int i = 0; i < n; ++i)
        push[i] = words[i];
    uint8_t entry[8];
    nv_gp_entry(entry, NV_VA_PUSH, (uint32_t)n * 4);
    uint32_t slot = nv_c.put % NV_GPFIFO_ENTRIES;
    for (int i = 0; i < 8; ++i)
        nv_c.sys[slot * 8 + i] = entry[i];
    __asm__ volatile("mfence" ::: "memory");
    nv_c.put = (nv_c.put + 1) % NV_GPFIFO_ENTRIES;
    nv_wr32(nv_c.vram, 6 * NV_PT_PAGE + NV_USERD_GP_PUT, nv_c.put);
    (void)nv_rd32(nv_c.vram, 6 * NV_PT_PAGE + NV_USERD_GP_PUT); // дождаться, пока запись дойдёт до карты
    nvidia_reg_write(nv_c.bar0, NV_DOORBELL_REG,
                     nv_doorbell_token(nv_c.runlist, nv_c.chid));
}

// Кусок из двух семафоров: в системную память и в видеопамять.
static const char *nv_chan_submit(const struct nvidia_card *card,
                                  struct nvidia_chan_test *r,
                                  nvidia_log_fn log)
{
    nv_chan_lock();
    ++nv_c.serial;
    uint32_t want = 0x600D0000u | (nv_c.serial & 0xFFFF);
    uint32_t words[2 * NV_SEM_RELEASE_WORDS];
    int n = nv_push_sem_release(words, NV_VA_SEM_SYS, want, false);
    n += nv_push_sem_release(words + n, NV_VA_SEM_VRAM, want, false);
    nv_wr32(nv_c.sys, 2 * NV_PT_PAGE, 0);
    nv_wr32(nv_c.vram, 7 * NV_PT_PAGE, 0);
    nv_kick_words(words, n);
    nvidia_gsp_log_value(log, "звонок, GP_PUT", nv_c.put);

    uint64_t t0 = nvidia_now_ms();
    while (nvidia_now_ms() - t0 < (uint64_t)NV_CHAN_WAIT_MS) {
        r->sem_sys = nv_rd32(nv_c.sys, 2 * NV_PT_PAGE);
        r->sem_vram = nv_rd32(nv_c.vram, 7 * NV_PT_PAGE);
        if (r->sem_sys == want && r->sem_vram == want)
            break;
        sched_yield();
    }
    r->ms = (uint32_t)(nvidia_now_ms() - t0);
    r->gp_get = nv_rd32(nv_c.vram, 6 * NV_PT_PAGE + NV_USERD_GP_GET);
    nvidia_gsp_log_value(log, "ждал семафоров, мс", r->ms);
    nvidia_gsp_log_value(log, "семафор в системной памяти", r->sem_sys);
    nvidia_gsp_log_value(log, "семафор в видеопамяти", r->sem_vram);
    nvidia_gsp_log_value(log, "ожидалось", want);
    nv_log_channel_state(card, log);
    nv_chan_unlock();
    if (r->sem_sys != want && r->sem_vram != want)
        return "канал не исполнил команды";
    if (r->sem_sys != want)
        return "семафор в системную память не дошёл";
    if (r->sem_vram != want)
        return "семафор в видеопамять не дошёл";
    return NULL;
}

// Завести канал, если его ещё нет. NULL значит готов.
static const char *nv_chan_ensure(const struct nvidia_card *card,
                                  nvidia_log_fn log)
{
    if (nv_c.ready)
        return NULL;
    nv_c.bar0 = card->bar0;
    const char *err = nv_chan_setup(card, log);
    if (err) {
        nv_teardown(card, log);
        nvidia_gsp_restore_bar1(card, log);
        nvidia_gsp_drain_messages(log);
        return err;
    }
    // Выделение объектов могло снова забрать BAR1, а без него застынет экран.
    nvidia_gsp_restore_bar1(card, log);
    return NULL;
}

// Объект копировщика на канале и SET_OBJECT на подканал 4.
static const char *nv_chan_copy_object(const struct nvidia_card *card,
                                       nvidia_log_fn log)
{
    if (nv_c.copy)
        return NULL;
    if (!nv_c.ready)
        return "канала нет";
    uint8_t p[NV_CE_PARAMS_SIZE];
    nv_build_copy_params(p, nv_c.engine);
    const char *err = nvidia_gsp_rm_alloc(card, NV_RM_CHAN, NV_RM_COPY,
                                          NV_CLASS_COPY, p, sizeof(p), log);
    if (err) {
        nvidia_gsp_restore_bar1(card, log);
        return err;
    }
    nvidia_gsp_restore_bar1(card, log);
    nv_c.copy = true;
    nv_log_line(log, "объект копировщика c7b5 заведён");
    uint32_t w[NV_CE_OBJECT_WORDS];
    int n = nv_ce_set_object(w);
    uint32_t ms = 0;
    // chanRun ниже по файлу; объявление через внешний прототип в этом TU.
    extern bool nv_chan_run(const uint32_t *words, int n, uint32_t timeout_ms,
                            uint32_t *ms_out);
    if (!nv_chan_run(w, n, NV_CHAN_WAIT_MS, &ms))
        return "копировщик не встал на подканал";
    return NULL;
}

// Кусок команд, за ним семафор с ожиданием простоя движка. Ждём его, крутясь первые
// пару миллисекунд (вывод кадра ждать не любит), дальше уступая процессор.
bool nv_chan_run(const uint32_t *words, int n, uint32_t timeout_ms,
                 uint32_t *ms_out)
{
    if (!nv_c.ready || n < 0 ||
        n + NV_SEM_RELEASE_WORDS > (int)(NV_PT_PAGE / 4))
        return false;
    nv_chan_lock();
    static uint32_t buf[NV_PT_PAGE / 4];
    for (int i = 0; i < n; ++i)
        buf[i] = words[i];
    ++nv_c.serial;
    uint32_t want = nv_c.serial;
    int total = n + nv_push_sem_release(buf + n, NV_VA_SEM_SYS + NV_RUN_SEM,
                                        want, true);
    nv_kick_words(buf, total);
    uint64_t t0 = nvidia_now_ms();
    uint64_t spins = 0;
    bool done = false;
    for (;;) {
        if (nv_rd32(nv_c.sys, 2 * NV_PT_PAGE + NV_RUN_SEM) == want) {
            done = true;
            break;
        }
        uint64_t dt = nvidia_now_ms() - t0;
        if (dt >= timeout_ms)
            break;
        if (dt >= NV_SPIN_MS || ++spins > NV_SPIN_LIMIT)
            sched_yield();
        else
            __asm__ volatile("pause" ::: "memory");
    }
    if (ms_out)
        *ms_out = (uint32_t)(nvidia_now_ms() - t0);
    if (!done)
        nv_c.stuck = true;
    nv_chan_unlock();
    return done;
}

static bool nv_chan_stuck(void)
{
    return nv_c.stuck;
}

static bool nv_chan_ready(void)
{
    return nv_c.ready && nv_c.copy && !nv_c.stuck;
}

// После падения канал не оживить: убираю его целиком и завожу заново.
static const char *nv_chan_reset(const struct nvidia_card *card,
                                 nvidia_log_fn log)
{
    nv_teardown(card, log);
    nv_c.stuck = false;
    nvidia_gsp_restore_bar1(card, log);
    const char *err = nv_chan_ensure(card, log);
    if (err)
        return err;
    return nv_chan_copy_object(card, log);
}

static volatile uint8_t *nv_chan_sys_page(void)
{
    return nv_c.sys + 2 * NV_PT_PAGE;
}

static uint64_t nv_chan_sys_page_phys(void)
{
    return nv_c.sys_phys + 2 * NV_PT_PAGE;
}

static volatile uint8_t *nv_chan_vram_page(void)
{
    return nv_c.vram + 7 * NV_PT_PAGE;
}

static uint64_t nv_chan_sys_page_va(void)
{
    return NV_VA_SEM_SYS;
}

static uint64_t nv_chan_vram_page_va(void)
{
    return NV_VA_SEM_VRAM;
}

static void nv_chan_log_state(nvidia_log_fn log)
{
    if (!nv_c.vram)
        return;
    nvidia_gsp_log_value(log, "USERD GP_GET",
                         nv_rd32(nv_c.vram, 6 * NV_PT_PAGE + NV_USERD_GP_GET));
    nvidia_gsp_log_value(log, "USERD GP_PUT",
                         nv_rd32(nv_c.vram, 6 * NV_PT_PAGE + NV_USERD_GP_PUT));
    nvidia_gsp_log_value(log, "семафор chanRun",
                         nv_rd32(nv_c.sys, 2 * NV_PT_PAGE + NV_RUN_SEM));
    nvidia_gsp_log_value(log, "ожидался", nv_c.serial);
    if (nv_c.chram)
        nvidia_gsp_log_value(log, "CHRAM канала",
                             nvidia_reg_read(nv_c.bar0,
                                             nv_c.chram + nv_c.chid * 4));
}

struct nvidia_chan_test nvidia_gsp_channel_test(const struct nvidia_card *card,
                                                nvidia_log_fn log)
{
    struct nvidia_chan_test r;
    memset(&r, 0, sizeof(r));
    const char *err = nv_chan_ensure(card, log);
    if (err) {
        r.problem = err;
        return r;
    }
    r.chid = nv_c.chid;
    r.runlist = nv_c.runlist;
    r.problem = nv_chan_submit(card, &r, log);
    r.ok = !r.problem;
    nvidia_gsp_drain_messages(log);
    return r;
}

// Копировщик видеокарты за работой. «gpu ce» проверяет его на деле: заливка в
// видеопамять, копия из системной памяти туда и обратно, всё читается процессором
// и сверяется. Потом замер: кадр 1920x1080 процессором через BAR1 и копировщиком.
// После удачной проверки вывод кадра можно пустить через копировщик: «gpu ce on».
// Если копировщик хоть раз не ответил вовремя, он выключается, всё идёт через BAR1.
#define NV_VRAM_TEST 0x40500000ull
#define NV_VRAM_TEST_BYTES (8ull << 20)
#define NV_TEST_W 256u
#define NV_TEST_H 64u
#define NV_TEST_PITCH 4096u
#define NV_BENCH_W 1920u
#define NV_BENCH_H 1080u
#define NV_BENCH_REPS 4u
#define NV_TEST_WAIT_MS 1000u
#define NV_BLIT_WAIT_MS 100u
// Меньше этого копирует процессор: дорога до карты и обратно дороже самой копии.
#define NV_BLIT_MIN_BYTES (64ull * 1024)
#define NV_MAX_FRAMES 8

struct nv_ce_frame {
    volatile uint8_t *virt;
    uint64_t vram, bytes;
};

static struct nv_ce_frame nv_frames[NV_MAX_FRAMES];
static int nv_frame_count = 0;
static bool nv_ce_tested = false, nv_ce_on = false;

static uint32_t nv_pattern(uint32_t i)
{
    return i * 2654435761u ^ 0x5A5A0000u;
}

static bool nv_vram_frame(const volatile uint8_t *p, uint64_t span,
                          uint64_t *vram)
{
    for (int i = 0; i < nv_frame_count; ++i) {
        const struct nv_ce_frame *f = &nv_frames[i];
        if (p < f->virt || p >= f->virt + f->bytes)
            continue;
        uint64_t off = (uint64_t)(p - f->virt);
        if (off + span > f->bytes)
            return false;
        *vram = f->vram + off;
        return true;
    }
    return false;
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

static bool nv_ce_run(const uint32_t *w, int n, uint32_t wait, uint32_t *ms)
{
    return nv_chan_run(w, n, wait, ms);
}

static const char *nv_check_fill(volatile uint8_t *test, nvidia_log_fn log)
{
    const uint32_t COLOR = 0x00C0FFEE;
    uint32_t w[NV_CE_FILL_WORDS];
    struct nv_ce_surface dst = {NV_VRAM_TEST, false, NV_TEST_PITCH, false};
    int n = nv_ce_fill(w, &dst, NV_TEST_W, NV_TEST_H, COLOR);
    for (uint32_t y = 0; y < NV_TEST_H; ++y)
        *(volatile uint32_t *)(void *)(test + y * NV_TEST_PITCH) = 0;
    uint32_t ms = 0;
    if (!nv_ce_run(w, n, NV_TEST_WAIT_MS, &ms))
        return "заливка не закончилась вовремя";
    nvidia_gsp_log_value(log, "заливка, мс", ms);
    uint32_t bad = 0;
    for (uint32_t y = 0; y < NV_TEST_H; ++y)
        for (uint32_t x = 0; x < NV_TEST_W; ++x)
            if (((volatile uint32_t *)(void *)(test + y * NV_TEST_PITCH))[x] != COLOR)
                ++bad;
    // Справа от прямоугольника заливка лезть не должна.
    uint32_t beyond = ((volatile uint32_t *)(void *)test)[NV_TEST_W];
    nvidia_gsp_log_value(log, "заливка, неверных точек", bad);
    if (bad)
        return "заливка легла не туда";
    if (beyond == COLOR)
        return "заливка вылезла за край";
    nv_log_line(log, "заливка верна");
    return NULL;
}

static const char *nv_check_copy(volatile uint8_t *test, uint64_t sys_phys,
                                  nvidia_log_fn log)
{
    const uint32_t ROW = NV_TEST_W * 4;
    uint32_t *src =
        (uint32_t *)(uintptr_t)(sys_phys + pmm_get_hhdmoffset());
    uint32_t *back =
        (uint32_t *)(uintptr_t)(sys_phys + ROW * NV_TEST_H + pmm_get_hhdmoffset());
    for (uint32_t i = 0; i < NV_TEST_W * NV_TEST_H; ++i) {
        src[i] = nv_pattern(i);
        back[i] = 0;
    }
    uint32_t w[NV_CE_COPY_WORDS];
    struct nv_ce_surface s1 = {sys_phys, true, ROW, false};
    struct nv_ce_surface d1 = {NV_VRAM_TEST, false, NV_TEST_PITCH, false};
    int n = nv_ce_copy(w, &s1, &d1, ROW, NV_TEST_H);
    uint32_t ms = 0;
    if (!nv_ce_run(w, n, NV_TEST_WAIT_MS, &ms))
        return "копия в видеопамять не закончилась вовремя";
    nvidia_gsp_log_value(log, "копия в видеопамять, мс", ms);
    uint32_t bad = 0;
    for (uint32_t y = 0; y < NV_TEST_H; ++y)
        for (uint32_t x = 0; x < NV_TEST_W; ++x)
            if (((volatile uint32_t *)(void *)(test + y * NV_TEST_PITCH))[x] !=
                nv_pattern(y * NV_TEST_W + x))
                ++bad;
    nvidia_gsp_log_value(log, "копия туда, неверных точек", bad);
    if (bad)
        return "копия в видеопамять не сошлась";
    struct nv_ce_surface s2 = {NV_VRAM_TEST, false, NV_TEST_PITCH, false};
    struct nv_ce_surface d2 = {sys_phys + ROW * NV_TEST_H, true, ROW, false};
    n = nv_ce_copy(w, &s2, &d2, ROW, NV_TEST_H);
    if (!nv_ce_run(w, n, NV_TEST_WAIT_MS, &ms))
        return "копия обратно не закончилась вовремя";
    bad = 0;
    for (uint32_t i = 0; i < NV_TEST_W * NV_TEST_H; ++i)
        if (back[i] != nv_pattern(i))
            ++bad;
    nvidia_gsp_log_value(log, "копия обратно, неверных точек", bad);
    if (bad)
        return "копия в системную память не сошлась";
    nv_log_line(log, "копии туда и обратно верны");
    return NULL;
}

// Кадр 1920x1080: процессор через BAR1 против копировщика. Мегабайты в секунду.
static void nv_bench(volatile uint8_t *test, uint64_t sys_phys,
                     struct nvidia_ce_test *r, nvidia_log_fn log)
{
    const uint32_t PITCH = NV_BENCH_W * 4;
    const uint64_t BYTES = (uint64_t)PITCH * NV_BENCH_H;
    const uint32_t *src =
        (const uint32_t *)(uintptr_t)(sys_phys + pmm_get_hhdmoffset());
    uint64_t t0 = nvidia_now_ms();
    for (uint32_t k = 0; k < NV_BENCH_REPS; ++k)
        nv_copy_to_card(test, src, NV_BENCH_W, NV_BENCH_H, PITCH, NV_BENCH_W);
    __asm__ volatile("sfence" ::: "memory");
    r->cpu_ms = (uint32_t)(nvidia_now_ms() - t0);
    uint32_t w[NV_CE_COPY_WORDS];
    struct nv_ce_surface s = {sys_phys, true, PITCH, false};
    struct nv_ce_surface d = {NV_VRAM_TEST, false, PITCH, false};
    int n = nv_ce_copy(w, &s, &d, PITCH, NV_BENCH_H);
    t0 = nvidia_now_ms();
    for (uint32_t k = 0; k < NV_BENCH_REPS; ++k)
        if (!nv_ce_run(w, n, NV_TEST_WAIT_MS, NULL)) {
            nv_log_line(log, "копировщик не успел в замере");
            return;
        }
    r->ce_ms = (uint32_t)(nvidia_now_ms() - t0);
    uint64_t total = BYTES * NV_BENCH_REPS;
    r->cpu_mbs = r->cpu_ms ? (uint32_t)(total / 1000 / r->cpu_ms) : 0;
    r->ce_mbs = r->ce_ms ? (uint32_t)(total / 1000 / r->ce_ms) : 0;
    nvidia_gsp_log_value(log, "кадр 1920x1080 x4, процессор, мс", r->cpu_ms);
    nvidia_gsp_log_value(log, "кадр 1920x1080 x4, копировщик, мс", r->ce_ms);
    nvidia_gsp_log_value(log, "процессор, МБ/с", r->cpu_mbs);
    nvidia_gsp_log_value(log, "копировщик, МБ/с", r->ce_mbs);
}

// Пробы: по одной точке на каждый способ адресации, каждая на живом канале. Если
// проба уронила канал, журнал получает состояние канала и событие RC от GSP, а
// канал заводится заново. Так один запуск отвечает, что именно копировщику не нравится.
#define NV_PROBE_PX 64u
#define NV_PROBE_OFF 0x800ull
#define NV_PROBE_WAIT_MS 500u

enum nv_probe {
    NV_FILL_PHYS,
    NV_FILL_PHYS_LINES,
    NV_FILL_VIRT,
    NV_COPY_PHYS,
    NV_COPY_PHYS_LINES,
    NV_COPY_VIRT,
    NV_PROBES
};

static const char *const NV_PROBE_NAMES[NV_PROBES] = {
    "заливка одной строки, физический адрес",
    "заливка четырёх строк, физический адрес",
    "заливка, адрес в окне карты",
    "копия из системной памяти, физические адреса",
    "копия четырёх строк, физические адреса",
    "копия из системной памяти, адреса в окне карты",
};

static volatile uint32_t *nv_probe_target(enum nv_probe p, volatile uint8_t *test)
{
    if (p == NV_FILL_VIRT || p == NV_COPY_VIRT)
        return (volatile uint32_t *)(void *)(nv_chan_vram_page() + NV_PROBE_OFF);
    return (volatile uint32_t *)(void *)(test + (uint64_t)p * 4 * NV_TEST_PITCH);
}

static int nv_probe_words(enum nv_probe p, uint32_t *w, uint32_t color)
{
    uint64_t test_at = NV_VRAM_TEST + (uint64_t)p * 4 * NV_TEST_PITCH;
    switch (p) {
    case NV_FILL_PHYS: {
        struct nv_ce_surface d = {test_at, false, NV_TEST_PITCH, false};
        return nv_ce_fill(w, &d, NV_PROBE_PX, 1, color);
    }
    case NV_FILL_PHYS_LINES: {
        struct nv_ce_surface d = {test_at, false, NV_TEST_PITCH, false};
        return nv_ce_fill(w, &d, NV_PROBE_PX, 4, color);
    }
    case NV_FILL_VIRT: {
        struct nv_ce_surface d = {nv_chan_vram_page_va() + NV_PROBE_OFF, false, 0, true};
        return nv_ce_fill(w, &d, NV_PROBE_PX, 1, color);
    }
    case NV_COPY_PHYS: {
        struct nv_ce_surface s = {nv_chan_sys_page_phys() + NV_PROBE_OFF, true,
                                  NV_PROBE_PX * 4, false};
        struct nv_ce_surface d = {test_at, false, NV_TEST_PITCH, false};
        return nv_ce_copy(w, &s, &d, NV_PROBE_PX * 4, 1);
    }
    case NV_COPY_PHYS_LINES: {
        struct nv_ce_surface s = {nv_chan_sys_page_phys() + NV_PROBE_OFF, true,
                                  NV_PROBE_PX * 4, false};
        struct nv_ce_surface d = {test_at, false, NV_TEST_PITCH, false};
        return nv_ce_copy(w, &s, &d, NV_PROBE_PX * 4, 4);
    }
    case NV_COPY_VIRT: {
        struct nv_ce_surface s = {nv_chan_sys_page_va() + NV_PROBE_OFF, true,
                                  NV_PROBE_PX * 4, true};
        struct nv_ce_surface d = {nv_chan_vram_page_va() + NV_PROBE_OFF, false,
                                  NV_PROBE_PX * 4, true};
        return nv_ce_copy(w, &s, &d, NV_PROBE_PX * 4, 1);
    }
    default:
        return 0;
    }
}

static bool nv_probe(const struct nvidia_card *card, enum nv_probe p,
                     volatile uint8_t *test, nvidia_log_fn log)
{
    uint32_t color = 0xC0DE0000u | (uint32_t)p << 8 | 0x5A;
    uint32_t rows = p == NV_FILL_PHYS_LINES || p == NV_COPY_PHYS_LINES ? 4 : 1;
    volatile uint32_t *dst = nv_probe_target(p, test);
    for (uint32_t y = 0; y < rows; ++y)
        for (uint32_t x = 0; x < NV_PROBE_PX; ++x)
            dst[y * NV_TEST_PITCH / 4 + x] = 0;
    volatile uint32_t *src =
        (volatile uint32_t *)(void *)(nv_chan_sys_page() + NV_PROBE_OFF);
    for (uint32_t x = 0; x < NV_PROBE_PX * 4; ++x)
        src[x] = nv_pattern(x);
    bool copy = p == NV_COPY_PHYS || p == NV_COPY_PHYS_LINES || p == NV_COPY_VIRT;
    uint32_t w[NV_CE_FILL_WORDS];
    int n = nv_probe_words(p, w, color);
    uint32_t rc_before = nvidia_gsp_last_rc().count;
    bool done = nv_ce_run(w, n, NV_PROBE_WAIT_MS, NULL);
    uint32_t bad = 0;
    for (uint32_t y = 0; y < rows; ++y)
        for (uint32_t x = 0; x < NV_PROBE_PX; ++x)
            if (dst[y * NV_TEST_PITCH / 4 + x] !=
                (copy ? nv_pattern(y * NV_PROBE_PX + x) : color))
                ++bad;
    char line[120];
    int k = 0;
    for (const char *t = "проба: "; *t; ++t)
        line[k++] = *t;
    for (const char *t = NV_PROBE_NAMES[p]; *t && k < 100; ++t)
        line[k++] = *t;
    const char *tail = done && !bad ? ": да"
                       : done      ? ": закончилась, но данные не те"
                                   : ": канал встал";
    for (const char *t = tail; *t && k < 118; ++t)
        line[k++] = *t;
    line[k] = 0;
    nv_log_line(log, line);
    if (done) {
        if (bad)
            nvidia_gsp_log_value(log, "  неверных точек", bad);
        return !bad;
    }
    nvidia_gsp_log_value(log, "  неверных точек", bad);
    nv_chan_log_state(log);
    sched_sleep_ms(300);
    nvidia_gsp_drain_messages(log);
    struct nvidia_gsp_rc_event rc = nvidia_gsp_last_rc();
    if (rc.count != rc_before) {
        nvidia_gsp_log_value(log, "  RC, движок", rc.engine);
        nvidia_gsp_log_value(log, "  RC, канал", rc.chid);
        nvidia_gsp_log_value(log, "  RC, тип ошибки", rc.type);
        nvidia_gsp_log_value(log, "  RC, адрес промаха", rc.fault_addr);
        nvidia_gsp_log_value(log, "  RC, вид промаха", rc.fault_type);
    } else {
        nv_log_line(log, "  GSP о падении канала не сообщил");
    }
    const char *err = nv_chan_reset(card, log);
    if (err)
        nv_log_line(log, err);
    return false;
}

static const char *nv_ce_self_test(const struct nvidia_card *card,
                                   struct nvidia_ce_test *r, nvidia_log_fn log)
{
    const char *err = nv_chan_ensure(card, log);
    if (err)
        return err;
    err = nv_chan_copy_object(card, log);
    if (err)
        return err;
    static volatile uint8_t *test = NULL;
    if (!test)
        test = (volatile uint8_t *)nvidia_vram_map(card, NV_VRAM_TEST,
                                                   NV_VRAM_TEST_BYTES, true);
    if (!test)
        return "проверочная видеопамять не отобразилась";
    bool ok[NV_PROBES];
    for (int p = 0; p < NV_PROBES; ++p) {
        ok[p] = nv_probe(card, (enum nv_probe)p, test, log);
        if (nv_chan_stuck())
            return "канал не поднялся после пробы";
    }
    if (!ok[NV_FILL_PHYS_LINES] || !ok[NV_COPY_PHYS_LINES])
        return "физические адреса не работают, дальше не проверяю";
    // В UltraDesktop самый большой contiguous кусок buddy — 2048 страниц (8 МиБ),
    // а кадр замера 1920x1080x4 чуть больше. Поэтому маленькая проверка и замер
    // берут разные блоки: 32 страницы под паттерн и 2025 страниц под кадр.
    const uint32_t small_pages = 32;
    uint64_t sys = nvidia_alloc_below(small_pages, 1ull << 32);
    if (!sys)
        return "нет системной памяти под проверку";
    const uint32_t bench_pages =
        (uint32_t)(((uint64_t)NV_BENCH_W * NV_BENCH_H * 4 + NV_PT_PAGE - 1) /
                   NV_PT_PAGE);
    uint64_t bench_sys = nvidia_alloc_below(bench_pages, 1ull << 32);
    if (!bench_sys) {
        nvidia_free_below(sys, small_pages);
        return "нет системной памяти под замер";
    }
    nvidia_gsp_log_value(log, "системная память проверки", sys);
    err = nv_check_fill(test, log);
    if (!err)
        err = nv_check_copy(test, sys, log);
    if (!err)
        nv_bench(test, bench_sys, r, log);
    nvidia_free_below(sys, small_pages);
    nvidia_free_below(bench_sys, bench_pages);
    return err;
}

// Вывод кадра. Вызывается, когда картинку можно отдать копировщику.
bool nvidia_ce_blit(volatile uint8_t *dst, uint32_t dst_pitch, uint64_t src_phys,
                    uint32_t src_pitch, uint32_t row_bytes, uint32_t rows)
{
    if (!nv_ce_on || !rows || (uint64_t)row_bytes * rows < NV_BLIT_MIN_BYTES)
        return false;
    uint64_t vram = 0;
    if (!nv_vram_frame(dst, (uint64_t)dst_pitch * (rows - 1) + row_bytes,
                       &vram))
        return false;
    if (!nv_chan_ready()) {
        nv_ce_on = false;
        return false;
    }
    // Процессор мог только что писать в этот кадр через WC: пусть дойдёт раньше копии.
    __asm__ volatile("sfence" ::: "memory");
    uint32_t w[NV_CE_COPY_WORDS];
    struct nv_ce_surface s = {src_phys, true, src_pitch, false};
    struct nv_ce_surface d = {vram, false, dst_pitch, false};
    int n = nv_ce_copy(w, &s, &d, row_bytes, rows);
    if (nv_ce_run(w, n, NV_BLIT_WAIT_MS, NULL))
        return true;
    nv_ce_on = false;
    klog_loginfo("[nvidia] копировщик не ответил за %u мс, вывод снова через BAR1\n\r",
                 NV_BLIT_WAIT_MS);
    return false;
}

void nvidia_ce_register_frame(volatile uint8_t *virt, uint64_t vram,
                              uint64_t bytes)
{
    if (!virt || !bytes)
        return;
    for (int i = 0; i < nv_frame_count; ++i)
        if (nv_frames[i].virt == virt) {
            nv_frames[i].virt = virt;
            nv_frames[i].vram = vram;
            nv_frames[i].bytes = bytes;
            return;
        }
    if (nv_frame_count < NV_MAX_FRAMES) {
        nv_frames[nv_frame_count].virt = virt;
        nv_frames[nv_frame_count].vram = vram;
        nv_frames[nv_frame_count].bytes = bytes;
        ++nv_frame_count;
    }
}

struct nvidia_ce_test nvidia_gsp_copy_test(const struct nvidia_card *card,
                                           nvidia_log_fn log)
{
    struct nvidia_ce_test r;
    memset(&r, 0, sizeof(r));
    r.problem = nv_ce_self_test(card, &r, log);
    r.ok = !r.problem;
    if (r.ok)
        nv_ce_tested = true;
    nvidia_gsp_drain_messages(log);
    return r;
}

const char *nvidia_ce_set_present(bool on)
{
    if (!on) {
        nv_ce_on = false;
        return NULL;
    }
    if (!nv_ce_tested)
        return "сначала gpu ce: копировщик не проверен";
    if (nv_chan_stuck())
        return "копировщик уже однажды завис, нужна перезагрузка";
    if (!nv_frame_count)
        return "кадров на карте нет, сначала gpu second yes";
    nv_ce_on = true;
    return NULL;
}

bool nvidia_ce_present_on(void)
{
    return nv_ce_on;
}
