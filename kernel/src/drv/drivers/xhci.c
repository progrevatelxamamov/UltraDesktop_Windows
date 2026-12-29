// xHCI (USB 3.x/2.0 хост-контроллер): опросная модель, без прерываний,
// механика колец/TRB и перечисления - из ЫвакОС (kernel/src/drivers/xhci.cpp,
// https://github.com/philipbox-dev/YvakOS.git), адаптировано под
// drvm/inoutservice/diskservice UltraDesktop. Сеть/звук/сенсор ЫвакОС здесь
// не портированы: нужны клавиатура и мышь (HID boot + generic отчёты,
// LED-индикаторы Caps/Num/Scroll Lock) и USB-накопители (MSC -> diskservice).
//
// Контроллером владеет один поток (xhci_thread): только он трогает кольца
// событий. Дисковые запросы из чужих потоков идут через почтовый ящик
// (g_req*), как в ЫвакОС.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <memory.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/malloc.h>
#include <drv/drvm.h>
#include <scheduler/scheduler.h>
#include <services/inoutservice.h>
#include <services/diskservice.h>
#include <klog.h>
#include <stb.h>

/* ========================================================================= */
/*  TRB и кольца                                                              */
/* ========================================================================= */

typedef struct __attribute__((packed)) {
    uint64_t param;
    uint32_t status;
    uint32_t control;
} trb_t;

#define RING_TRBS 64

typedef struct {
    trb_t   *trb;
    uint64_t phys;
    int      enq;
    uint8_t  cycle;
} ring_t;

static volatile uint8_t *g_cap = NULL;
static volatile uint8_t *g_op  = NULL;
static volatile uint8_t *g_rt  = NULL;
static volatile uint32_t *g_db = NULL;
static int      g_ctxSize  = 32;
static int      g_maxPorts = 0;
static uint64_t *g_dcbaa   = NULL;
static bool     g_portDone[256];

static ring_t  g_cmd;
static trb_t  *g_evt     = NULL;
static uint64_t g_evtPhys = 0;
static int     g_evtDeq  = 0;
static uint8_t g_evtCcs  = 1;

#define MAX_HC 4
typedef struct {
    volatile uint8_t *cap, *op, *rt;
    volatile uint32_t *db;
    int      ctxSize, maxPorts;
    uint64_t *dcbaa;
    ring_t   cmd;
    trb_t   *evt;
    uint64_t evtPhys;
    int      evtDeq;
    uint8_t  evtCcs;
    bool     portDone[256];
    int      portState[256];   /* последнее известное состояние CCS корневого порта */
} hc_t;

static hc_t g_hc[MAX_HC];
static int  g_nhc    = 0;
static int  g_curHc  = 0;
static int  g_lastCC = -1;   /* код завершения последнего запроса по нулевой точке */

/* Время/сон: только поток-владелец может спать в ожидании событий. */
static uint64_t g_ownerTid = 0;   /* tid потока xhci_thread, 0 = ещё не встал */

static uint64_t now_ms(void) { return sched_get_time_ns() / 1000000ull; }

static void msleep(uint64_t ms) { sched_sleep_ms(ms); }

/* Короткая прокрутка, дальше сон по 1 мс: быстрее отвечает на события,
   не греет ядро вхолостую (как waitStep в ЫвакОС). */
#define SPIN_BEFORE_SLEEP 6000
static bool may_nap(void) {
    thread_t *cur = sched_get_current();
    return cur && g_ownerTid && cur->tid == g_ownerTid;
}

static inline uint32_t rd32(volatile uint8_t *base, uint64_t off) {
    return *(volatile uint32_t *)(base + off);
}
static inline void wr32(volatile uint8_t *base, uint64_t off, uint32_t v) {
    *(volatile uint32_t *)(base + off) = v;
}
static inline void wr64(volatile uint8_t *base, uint64_t off, uint64_t v) {
    *(volatile uint64_t *)(base + off) = v;
}

/* ========================================================================= */
/*  DMA-память ниже 4 ГиБ (контроллер без AC64 их не увидит)                  */
/* ========================================================================= */

static inline uint64_t xhci_virt2phys(const void *v) {
    return (uint64_t)(uintptr_t)v - pmm_get_hhdmoffset();
}
static inline void *xhci_phys2virt(uint64_t p) {
    return (void *)(uintptr_t)(p + pmm_get_hhdmoffset());
}

/* Страница, гарантированно ниже 4 ГиБ. pmm обычно и так отдаёт низкие
   страницы первым, но проверяем и перебираем, если вдруг улетело выше. */
static void *dma_page_below4g(void) {
    for (int i = 0; i < 64; ++i) {
        void *v = pmm_alloc(1);
        if (!v) return NULL;
        if (xhci_virt2phys(v) < 0x100000000ull) {
            memset(v, 0, 4096);
            return v;
        }
        pmm_free(v, 1);
    }
    return NULL;
}

/* Непрерывный блок под данные MSC: от 1 МБ вниз (Куски ЫвакОС: 2048 секторов
   для SuperSpeed, 240 для USB 2.0). Возвращает virt-указатель, *out_phys -
   физ. адрес, *out_sectors - сколько секторов влезает. */
static void *dma_big_below4g(int want_sectors, uint64_t *out_phys, int *out_sectors) {
    static const int tries[] = { 2048, 1024, 512, 240, 120 };
    for (unsigned t = 0; t < sizeof(tries) / sizeof(tries[0]); ++t) {
        int sec = tries[t] < want_sectors ? tries[t] : want_sectors;
        size_t pages = ((size_t)sec * 512 + 4095) / 4096;
        int order = 0;
        while (((size_t)1 << order) < pages) ++order;
        /* pmm_alloc_order отдаёт HHDM-указатель; адрес ведём по нему же */
        extern void *pmm_alloc_order(int order);
        void *v = pmm_alloc_order(order);
        if (!v) continue;
        uint64_t p = xhci_virt2phys(v);
        if (p >= 0x100000000ull || p + pages * 4096ull >= 0x100000000ull) {
            extern void pmm_free_order(void *addr, int order);
            pmm_free_order(v, order);   /* выше 4 ГиБ: пробуем меньше */
            continue;
        }
        memset(v, 0, pages * 4096);
        *out_phys = p;
        *out_sectors = sec;
        return v;
    }
    return NULL;
}

/* ========================================================================= */
/*  Кольца: инициализация, помещение TRB, события, doorbell                  */
/* ========================================================================= */

static void ring_init(ring_t *r) {
    void *v = dma_page_below4g();
    r->trb = (trb_t *)v;
    r->phys = xhci_virt2phys(v);
    r->enq = 0;
    r->cycle = 1;
    /* Звено (Link TRB) в конце кольца: тип 6, toggle на следующем проходе */
    r->trb[RING_TRBS - 1].param = r->phys;
    r->trb[RING_TRBS - 1].status = 0;
    r->trb[RING_TRBS - 1].control = (6u << 10) | (1u << 1);
}

static uint64_t ring_push(ring_t *r, uint64_t param, uint32_t status, uint32_t control) {
    trb_t *t = &r->trb[r->enq];
    uint64_t phys = r->phys + (uint64_t)r->enq * sizeof(trb_t);
    t->param = param;
    t->status = status;
    t->control = (control & ~1u) | r->cycle;
    if (++r->enq == RING_TRBS - 1) {
        /* Звено посреди цепочки TRB само должно нести флаг цепочки */
        r->trb[RING_TRBS - 1].control = (6u << 10) | (1u << 1) | r->cycle | (control & (1u << 4));
        r->enq = 0;
        r->cycle ^= 1;
    }
    return phys;
}

static void ring_doorbell(uint32_t slot, uint32_t target) { g_db[slot] = target; }

/* Обработчик событий передачи устройства (HID-отчёты и т.п.), определён ниже */
static void handle_xfer(int c, const trb_t *ev, int cc);

/* Забрать следующее событие нужного типа (wantType 0 - любое).
   Возвращает код завершения (0 при таймауте). События-передачи попутно
   уходят в handle_xfer, чтобы не терялись отчёты HID. */
static int wait_event(trb_t *out, uint64_t timeoutMs, int wantType, uint64_t wantTrb) {
    uint64_t t0 = now_ms();
    uint32_t spins = 0;
    for (;;) {
        trb_t *e = &g_evt[g_evtDeq];
        if ((e->control & 1u) == g_evtCcs) {
            trb_t cur = *e;
            if (++g_evtDeq == RING_TRBS) { g_evtDeq = 0; g_evtCcs ^= 1; }
            wr64(g_rt, 0x20 + 0x18, (g_evtPhys + (uint64_t)g_evtDeq * sizeof(trb_t)) | (1u << 3));
            int type = (int)((cur.control >> 10) & 0x3F);
            int cc = (int)((cur.status >> 24) & 0xFF);
            if ((wantType == 0 || type == wantType) && (!wantTrb || cur.param == wantTrb)) {
                *out = cur;
                return cc;
            }
            if (type == 32) handle_xfer(g_curHc, &cur, cc);
            continue;
        }
        if (now_ms() - t0 > timeoutMs) return 0;
        if (spins < SPIN_BEFORE_SLEEP || !may_nap()) {
            ++spins;
            __asm__ volatile("pause");
        } else {
            sched_sleep_ms(1);
        }
    }
}

/* Неблокирующий разбор уже пришедших событий (основной цикл потока). */
static void pump_events(void) {
    for (;;) {
        trb_t *e = &g_evt[g_evtDeq];
        if ((e->control & 1u) != g_evtCcs) return;
        trb_t cur = *e;
        if (++g_evtDeq == RING_TRBS) { g_evtDeq = 0; g_evtCcs ^= 1; }
        wr64(g_rt, 0x20 + 0x18, (g_evtPhys + (uint64_t)g_evtDeq * sizeof(trb_t)) | (1u << 3));
        int type = (int)((cur.control >> 10) & 0x3F);
        int cc = (int)((cur.status >> 24) & 0xFF);
        if (type == 32) handle_xfer(g_curHc, &cur, cc);
        /* Прочие типы (команды, порт, будильник...) здесь не ждут */
    }
}

/* Передача BIOS -> ОС: попросить прошивку отпустить контроллер */
static void bios_handoff(void) {
    uint32_t hcc1 = rd32(g_cap, 0x10);
    uint64_t off = (uint64_t)((hcc1 >> 16) & 0xFFFF) * 4;
    while (off) {
        uint32_t cap = rd32(g_cap, off);
        if ((cap & 0xFF) == 1) {
            wr32(g_cap, off, cap | (1u << 24));   /* OS owns change */
            for (int i = 0; i < 200; ++i) {
                if (!(rd32(g_cap, off) & (1u << 16))) break;
                msleep(2);
            }
            wr32(g_cap, off + 4, 0);              /* прерывания не включаем */
            break;
        }
        uint8_t next = (uint8_t)((cap >> 8) & 0xFF);
        if (!next) break;
        off += (uint64_t)next * 4;
    }
}

/* Intel: маршрутизировать порты с EHCI на xHCI (USB2PRM/USB3PRM).
   Без этого на Intel-машинах часть портов не видна контроллеру вовсе. */
static void route_intel_ports(device_t *dev) {
    if (dev->vendor_id != 0x8086) return;
    uint32_t usb3 = pci_cfg_read32(dev->bus_num, dev->slot, dev->func, 0xDC);
    uint32_t was3 = pci_cfg_read32(dev->bus_num, dev->slot, dev->func, 0xD8);
    pci_cfg_write32(dev->bus_num, dev->slot, dev->func, 0xD8, usb3);
    uint32_t usb2 = pci_cfg_read32(dev->bus_num, dev->slot, dev->func, 0xD4);
    uint32_t was2 = pci_cfg_read32(dev->bus_num, dev->slot, dev->func, 0xD0);
    pci_cfg_write32(dev->bus_num, dev->slot, dev->func, 0xD0, usb2);
    kprintf(0, "[xhci] Intel: порты USB2 %x->%x, USB3 %x->%x\r\n",
            was2 & 0x7FFF, usb2 & 0x7FFF, was3 & 0x3F, usb3 & 0x3F);
}

static void save_hc(int i) {
    hc_t *h = &g_hc[i];
    h->cap = g_cap; h->op = g_op; h->rt = g_rt; h->db = g_db;
    h->ctxSize = g_ctxSize; h->maxPorts = g_maxPorts; h->dcbaa = g_dcbaa;
    h->cmd = g_cmd;
    h->evt = g_evt; h->evtPhys = g_evtPhys; h->evtDeq = g_evtDeq; h->evtCcs = g_evtCcs;
    for (int p = 0; p < 256; ++p) h->portDone[p] = g_portDone[p];
}

static void load_hc(int i) {
    hc_t *h = &g_hc[i];
    g_cap = h->cap; g_op = h->op; g_rt = h->rt; g_db = h->db;
    g_ctxSize = h->ctxSize; g_maxPorts = h->maxPorts; g_dcbaa = h->dcbaa;
    g_cmd = h->cmd;
    g_evt = h->evt; g_evtPhys = h->evtPhys; g_evtDeq = h->evtDeq; g_evtCcs = h->evtCcs;
    for (int p = 0; p < 256; ++p) g_portDone[p] = h->portDone[p];
    g_curHc = i;
}

/* ========================================================================= */
/*  Устройства                                                                */
/* ========================================================================= */

enum { DEV_NONE = 0, DEV_KBD = 1, DEV_MOUSE = 2 };   /* типы HID-устройств */

#define MAX_DEV 24
#define MAX_HUB 12
#define MAX_MSC 4

typedef struct {
    bool     used;
    int      slot;
    int      type;          /* DEV_KBD / DEV_MOUSE */
    int      ifNum;
    uint8_t  ledsSent;      /* что реально отправили в SET_REPORT (HID-биты) */
    uint8_t  ledsWant;      /* что хочет inoutservice (конвертировано в HID-биты) */
    int      epDci;
    ring_t   epRing;        /* нулевая точка */
    ring_t   intRing;       /* прерывистая точка HID */
    uint8_t *report;
    uint64_t reportPhys;
    int      reportLen;
    uint8_t *devctx;
    uint8_t *inctx;
    uint8_t *ctrlbuf;       /* DMA-страница: дескрипторы + LED-байт на +2048 */
    uint64_t ctrlPhys;
    int      hc;
    int      rootPort;
    uint32_t route;
    uint16_t vid, pid;
    bool     secondary;     /* второй HID-интерфейс того же слота: контексты общие */
    inout_device_t *inout;  /* регистрация в inoutservice */

    /* Раскладка отчёта (generic HID или boot: boot задаётся константами) */
    bool     parsed;        /* раскладка разобрана, boot-поля не нужны */
    int      repId;         /* id отчёта, к которому относится раскладка (-1: без id) */
    int      modBit;        /* битовый сдвиг поля модификаторов (8 бит) */
    int      keyBit;        /* битовый сдвиг массива кодов клавиш */
    int      keyCount;
    int      keySize;       /* бит на код (8) */
    int      xBit, xSize, yBit, ySize, wBit, wSize;
    bool     xSigned, ySigned, wSigned;
    int      btnBit;        /* битовый сдвиг кнопок мыши */
    bool     bootMode;      /* отчёт по boot-раскладке (8/3-4 байта) */

    uint8_t  prevKeys[32];  /* битовая карта HID usage (0..255) прошлого отчёта */
    uint8_t  prevMods;      /* прошлые модификаторы (биты E0..E7) */
    uint8_t  prevBtns;      /* прошлые кнопки мыши */
} xdev_t;

static xdev_t g_dev[MAX_DEV];
static int    g_ndev = 0;

typedef struct {
    bool     used;
    xdev_t   dev;           /* слот хаба (нулевая точка, буфер) */
    int      hc, rootPort, tier, nports;
    uint32_t route, speed;
    bool     ss;
    uint16_t live;          /* на каких портах устройство уже заведено */
    uint8_t  tries[16];
    uint8_t  fails[16];
} xhub_t;

static xhub_t g_hub[MAX_HUB];

static uint32_t port_speed_to_mps(uint32_t speed) {
    switch (speed) {
        case 1: return 8;     /* Low */
        case 2: return 64;    /* Full */
        case 3: return 512;   /* High */
        case 4: return 512;   /* Super */
        case 5: return 1024;  /* Super+ */
        default: return 512;
    }
}

static void free_page(void *v) {
    if (v) pmm_free(v, 1);
}

/* Сброс нулевой точки после STALL: иначе все следующие запросы молча
   не проходят (Reset Endpoint + Set TR Dequeue). */
static void ep0_reset(xdev_t *d) {
    trb_t ev;
    uint64_t cp = ring_push(&g_cmd, 0, 0, (14u << 10) | (1u << 16) | ((uint32_t)d->slot << 24));
    ring_doorbell(0, 0);
    wait_event(&ev, 200, 33, cp);
    uint64_t deq = d->epRing.phys + (uint64_t)d->epRing.enq * sizeof(trb_t);
    cp = ring_push(&g_cmd, deq | d->epRing.cycle, 0, (16u << 10) | (1u << 16) | ((uint32_t)d->slot << 24));
    ring_doorbell(0, 0);
    wait_event(&ev, 200, 33, cp);
}

static bool control_raw(xdev_t *d, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx,
                        uint16_t len, bool in, uint64_t dataPhys) {
    uint8_t setup[8];
    setup[0] = rt; setup[1] = req;
    setup[2] = (uint8_t)val; setup[3] = (uint8_t)(val >> 8);
    setup[4] = (uint8_t)idx; setup[5] = (uint8_t)(idx >> 8);
    setup[6] = (uint8_t)len; setup[7] = (uint8_t)(len >> 8);
    uint64_t sp;
    memcpy(&sp, setup, 8);
    uint32_t trt = len ? (in ? 3u : 2u) : 0u;
    ring_push(&d->epRing, sp, 8, (2u << 10) | (1u << 6) | (trt << 16));
    if (len) ring_push(&d->epRing, dataPhys ? dataPhys : d->ctrlPhys, len,
                       (3u << 10) | (in ? (1u << 16) : 0));
    uint64_t stTrb = ring_push(&d->epRing, 0, 0, (4u << 10) | (((len && in) ? 0u : 1u) << 16) | (1u << 5));
    ring_doorbell((uint32_t)d->slot, 1);
    trb_t ev;
    int cc = wait_event(&ev, 500, 32, stTrb);
    g_lastCC = cc;
    return cc == 1;
}

static bool control_full(xdev_t *d, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx,
                         uint16_t len, bool in, uint64_t dataPhys) {
    if (control_raw(d, rt, req, val, idx, len, in, dataPhys)) return true;
    ep0_reset(d);
    return false;
}

/* Обычный запрос по нулевой точке: данные в ctrlbuf устройства */
static bool control(xdev_t *d, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx,
                    uint16_t len, bool in) {
    return control_full(d, rt, req, val, idx, len, in, 0);
}

/* Enable Slot + Address Device (как addressDevice в ЫвакОС) */
static bool address_device(xdev_t *d, int rootPort, uint32_t route,
                           int parentSlot, int parentPort, uint32_t speed) {
    trb_t ev;
    uint64_t cmdPhys = ring_push(&g_cmd, 0, 0, (9u << 10));
    ring_doorbell(0, 0);
    int cc = wait_event(&ev, 500, 33, 0);
    if (cc != 1 || ev.param != cmdPhys) return false;
    int slot = (int)((ev.control >> 24) & 0xFF);
    if (slot <= 0) return false;

    d->slot = slot;
    d->devctx = (uint8_t *)dma_page_below4g();
    d->inctx  = (uint8_t *)dma_page_below4g();
    d->ctrlbuf = (uint8_t *)dma_page_below4g();
    if (!d->devctx || !d->inctx || !d->ctrlbuf) return false;
    d->ctrlPhys = xhci_virt2phys(d->ctrlbuf);
    ring_init(&d->epRing);
    g_dcbaa[slot] = xhci_virt2phys(d->devctx);

    uint32_t *icc = (uint32_t *)d->inctx;
    icc[1] = (1u << 0) | (1u << 1);
    uint32_t *sctx = (uint32_t *)(d->inctx + g_ctxSize);
    sctx[0] = (1u << 27) | (speed << 20) | (route & 0xFFFFF);
    sctx[1] = ((uint32_t)rootPort << 16);
    if (parentSlot && (speed == 1 || speed == 2))
        sctx[2] = ((uint32_t)parentSlot & 0xFF) | (((uint32_t)parentPort & 0xFF) << 8);
    uint8_t *ep0 = d->inctx + g_ctxSize * 2;
    uint32_t *e0 = (uint32_t *)ep0;
    e0[1] = (4u << 3) | (3u << 1) | (port_speed_to_mps(speed) << 16);
    *(uint64_t *)(ep0 + 8) = d->epRing.phys | 1;

    uint64_t cp = ring_push(&g_cmd, xhci_virt2phys(d->inctx), 0,
                            (11u << 10) | ((uint32_t)slot << 24));
    ring_doorbell(0, 0);
    cc = wait_event(&ev, 500, 33, 0);
    if (cc != 1 || ev.param != cp) return false;
    return true;
}

/* Отпустить слот и освободить память устройства */
static void release_dev(xdev_t *d) {
    if (d->inout) {
        inout_device_unregister(d->inout);
        d->inout = NULL;
    }
    if (d->slot) {
        trb_t ev;
        uint64_t cp = ring_push(&g_cmd, 0, 0, (10u << 10) | ((uint32_t)d->slot << 24));
        ring_doorbell(0, 0);
        wait_event(&ev, 200, 33, cp);
        if (g_dcbaa) g_dcbaa[d->slot] = 0;
    }
    if (!d->secondary) {
        free_page(d->devctx);
        free_page(d->inctx);
        free_page(d->ctrlbuf);
        free_page(d->epRing.trb);
    }
    free_page(d->report);
    free_page(d->intRing.trb);
    memset(d, 0, sizeof(*d));
}

static void msc_drop_route(int hc, int rootPort, uint32_t prefixRoute, int prefixTiers);

/* Маршрут устройства попадает под префикс: первые prefixTiers тетрад равны.
   prefixTiers=0 - корневое устройство (route==0). */
static bool route_under(uint32_t route, uint32_t prefixRoute, int prefixTiers) {
    if (prefixTiers <= 0) return route == 0;
    uint32_t mask = (prefixTiers >= 5) ? 0xFFFFFu : ((1u << (4 * prefixTiers)) - 1u);
    return (route & mask) == (prefixRoute & mask);
}

/* Убрать все устройства за отключённым портом хаба (или корня) */
static void drop_behind(int hc, int rootPort, uint32_t prefixRoute, int prefixTiers) {
    for (int i = g_ndev - 1; i >= 0; --i) {
        xdev_t *d = &g_dev[i];
        if (!d->used || d->hc != hc || d->rootPort != rootPort) continue;
        if (!route_under(d->route, prefixRoute, prefixTiers)) continue;
        release_dev(d);
        g_dev[i] = g_dev[g_ndev - 1];
        memset(&g_dev[g_ndev - 1], 0, sizeof(xdev_t));
        --g_ndev;
    }
    msc_drop_route(hc, rootPort, prefixRoute, prefixTiers);
}

/* ========================================================================= */
/*  HID: разбор report-дескриптора, отчёты -> inoutservice, LED              */
/* ========================================================================= */

/* Биты из отчёта по смещению/ширине */
static uint32_t get_bits(const uint8_t *rep, int len, int bitOff, int size) {
    uint32_t v = 0;
    for (int i = 0; i < size; ++i) {
        int bit = bitOff + i;
        int byte = bit >> 3;
        if (byte >= len) break;
        if ((rep[byte] >> (bit & 7)) & 1u) v |= (1u << i);
    }
    return v;
}

static int32_t get_signed(const uint8_t *rep, int len, int bitOff, int size) {
    uint32_t v = get_bits(rep, len, bitOff, size);
    if (size > 0 && size < 32 && (v & (1u << (size - 1))))
        return (int32_t)(v | (~0u << size));
    return (int32_t)v;
}

/* Разбор report-дескриптора HID в поля xdev_t. Возвращает тип устройства
   (DEV_KBD/DEV_MOUSE) или DEV_NONE, если нужных полей не нашлось.
   Раскладка фиксируется для первого подходящего report-id; устройства,
   у которых клавиатура и мышь на разных id, здесь не раскладываются -
   им нужен boot-режим. */
typedef struct {
    int modBit, keyBit, keyCount;
    int xBit, xSize, xSgn, yBit, ySize, ySgn, wBit, wSize, wSgn, btnBit;
} hid_fields_t;

static int hid_parse_layout(xdev_t *d, const uint8_t *desc, int len) {
    int usagePage = 0, reportSize = 0, reportCount = 0;
    int32_t logMin = 0;
    int curId = -1;
    int idOff[4] = {0, 0, 0, 0};
    int idVal[4] = {-1, -1, -1, -1};
    int nId = 0;
    hid_fields_t f;
    memset(&f, 0, sizeof(f));
    f.modBit = f.keyBit = f.xBit = f.yBit = f.wBit = f.btnBit = -1;
    hid_fields_t got;
    memset(&got, 0, sizeof(got));
    got.modBit = got.keyBit = got.xBit = got.yBit = got.wBit = got.btnBit = -1;
    int foundType = DEV_NONE;
    int foundId = -1;

    int usages[16];
    int nUsages = 0;
    int usageMin = -1;
    int stPage[4], stSize[4], stCount[4], stLogMin[4], stId[4];
    int sp = 0;

    for (int i = 0; i < len; ) {
        uint8_t b = desc[i];
        if (b == 0xFE) { i += 3 + desc[i + 1]; continue; }   /* длинный элемент */
        int szCode = b & 3;
        int sz = (szCode == 3) ? 4 : szCode;
        if (i + 1 + sz > len) break;
        uint32_t val = 0;
        for (int k = 0; k < sz; ++k) val |= (uint32_t)desc[i + 1 + k] << (8 * k);
        int32_t sval = (sz == 1) ? (int8_t)val : (sz == 2) ? (int16_t)val : (int32_t)val;
        int type = (b >> 2) & 3;
        int tag = (b >> 4) & 15;

        if (type == 0) {            /* Main */
            if (tag == 8) {         /* Input */
                bool isConst = (val & 1u) != 0;
                bool isVar = (val & 2u) != 0;
                int slot = -1;
                for (int k = 0; k < nId; ++k) if (idVal[k] == curId) slot = k;
                if (slot < 0 && nId < 4) { slot = nId++; idVal[slot] = curId; idOff[slot] = (curId > 0) ? 8 : 0; }
                if (slot >= 0) {
                    int off = idOff[slot];
                    if (!isConst && foundType == DEV_NONE) {
                        if (usagePage == 1 && isVar && reportSize == 1 && reportCount >= 1 &&
                            nUsages >= 1 && usages[0] >= 0xE0 && usages[0] <= 0xE7) {
                            if (f.modBit < 0) f.modBit = off;
                        } else if (usagePage == 1 && !isVar && reportSize == 8 && reportCount >= 1) {
                            int umin = (nUsages > 0) ? usages[0] : usageMin;
                            if (umin >= 0 && umin <= 0xFF && f.keyBit < 0) {
                                f.keyBit = off; f.keyCount = reportCount;
                            }
                        } else if (usagePage == 1 && isVar) {
                            int u = (nUsages > 0) ? usages[0] : usageMin;
                            int sgn = (logMin < 0) ? 1 : 0;
                            if (u == 0x30 && f.xBit < 0) { f.xBit = off; f.xSize = reportSize; f.xSgn = sgn; }
                            else if (u == 0x31 && f.yBit < 0) { f.yBit = off; f.ySize = reportSize; f.ySgn = sgn; }
                            else if (u == 0x38 && f.wBit < 0) { f.wBit = off; f.wSize = reportSize; f.wSgn = sgn; }
                        } else if (usagePage == 9 && isVar) {
                            if (f.btnBit < 0) f.btnBit = off;
                        }
                    }
                    idOff[slot] = off + reportSize * reportCount;
                }
                nUsages = 0; usageMin = -1;
            } else {
                nUsages = 0; usageMin = -1;
            }
        } else if (type == 1 && foundType == DEV_NONE) {     /* Global */
            if (tag == 0) usagePage = (int)val;
            else if (tag == 1) logMin = sval;
            else if (tag == 7) reportSize = (int)val;
            else if (tag == 9) reportCount = (int)val;
            else if (tag == 8) {    /* Report ID: зафиксировать прошлое или сбросить */
                int t = DEV_NONE;
                if (f.modBit >= 0 || f.keyBit >= 0) t = DEV_KBD;
                else if (f.xBit >= 0 && f.yBit >= 0) t = DEV_MOUSE;
                if (t != DEV_NONE) {
                    foundType = t; foundId = curId; got = f;
                } else {
                    f.modBit = f.keyBit = f.xBit = f.yBit = f.wBit = f.btnBit = -1;
                    f.keyCount = 0; f.xSize = f.ySize = f.wSize = 0;
                }
                curId = (int)val;
                bool known = false;
                for (int k = 0; k < nId; ++k) if (idVal[k] == curId) known = true;
                if (!known && nId < 4) { idVal[nId] = curId; idOff[nId] = 8; ++nId; }
            }
            else if (tag == 4) {    /* Push */
                if (sp < 4) {
                    stPage[sp] = usagePage; stSize[sp] = reportSize;
                    stCount[sp] = reportCount; stLogMin[sp] = (int)logMin; stId[sp] = curId;
                    ++sp;
                }
            } else if (tag == 5) {  /* Pop */
                if (sp > 0) {
                    --sp;
                    usagePage = stPage[sp]; reportSize = stSize[sp];
                    reportCount = stCount[sp]; logMin = stLogMin[sp]; curId = stId[sp];
                }
            }
        } else if (type == 2 && foundType == DEV_NONE) {     /* Local */
            if (tag == 0) { if (nUsages < 16) usages[nUsages++] = (int)val; }
            else if (tag == 1) usageMin = (int)val;
        }
        i += 1 + sz;
    }

    if (foundType == DEV_NONE) {
        if (f.modBit >= 0 || f.keyBit >= 0) { foundType = DEV_KBD; got = f; foundId = curId; }
        else if (f.xBit >= 0 && f.yBit >= 0) { foundType = DEV_MOUSE; got = f; foundId = curId; }
    }
    if (foundType == DEV_NONE) return DEV_NONE;

    d->parsed = true;
    d->repId = foundId;
    d->modBit = got.modBit; d->keyBit = got.keyBit; d->keyCount = got.keyCount; d->keySize = 8;
    d->xBit = got.xBit; d->xSize = got.xSize; d->xSigned = got.xSgn != 0;
    d->yBit = got.yBit; d->ySize = got.ySize; d->ySigned = got.ySgn != 0;
    d->wBit = got.wBit; d->wSize = got.wSize; d->wSigned = got.wSgn != 0;
    d->btnBit = got.btnBit;
    return foundType;
}

/* HID usage ID -> код evdev; 0 = не мапим (KEY_RESERVED) */
static uint16_t hid_usage_to_evdev(uint8_t u) {
    static const uint16_t letters[] = {
        30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38,     /* A..L  0x04.. */
        50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45,     /* M..X       ..0x1B */
        21, 44                                               /* Y,Z     0x1C,0x1D */
    };
    if (u >= 0x04 && u <= 0x1D) return letters[u - 0x04];
    if (u >= 0x1E && u <= 0x26) return (uint16_t)(KEY_1 + (u - 0x1E));   /* 1..9 */
    if (u == 0x27) return KEY_0;
    if (u >= 0x3A && u <= 0x43) return (uint16_t)(KEY_F1 + (u - 0x3A));  /* F1..F10 */
    switch (u) {
        case 0x28: return KEY_ENTER;
        case 0x29: return KEY_ESC;
        case 0x2A: return KEY_BACKSPACE;
        case 0x2B: return KEY_TAB;
        case 0x2C: return KEY_SPACE;
        case 0x2D: return KEY_MINUS;
        case 0x2E: return KEY_EQUAL;
        case 0x2F: return KEY_LEFTBRACE;
        case 0x30: return KEY_RIGHTBRACE;
        case 0x31: return KEY_BACKSLASH;
        case 0x33: return KEY_SEMICOLON;
        case 0x34: return KEY_APOSTROPHE;
        case 0x35: return KEY_GRAVE;
        case 0x36: return KEY_COMMA;
        case 0x37: return KEY_DOT;
        case 0x38: return KEY_SLASH;
        case 0x39: return KEY_CAPSLOCK;
        case 0x44: return KEY_F11;
        case 0x45: return KEY_F12;
        case 0x47: return KEY_SCROLLLOCK;
        case 0x49: return KEY_INSERT;
        case 0x4A: return KEY_HOME;
        case 0x4B: return KEY_PAGEUP;
        case 0x4C: return KEY_DELETE;
        case 0x4D: return KEY_END;
        case 0x4E: return KEY_PAGEDOWN;
        case 0x4F: return KEY_RIGHT;
        case 0x50: return KEY_LEFT;
        case 0x51: return KEY_DOWN;
        case 0x52: return KEY_UP;
        case 0x53: return KEY_NUMLOCK;
        case 0x54: return KEY_KPSLASH;
        case 0x55: return KEY_KPASTERISK;
        case 0x56: return KEY_KPMINUS;
        case 0x57: return KEY_KPPLUS;
        case 0x58: return KEY_KPENTER;
        case 0x59: return KEY_KP1;
        case 0x5A: return KEY_KP2;
        case 0x5B: return KEY_KP3;
        case 0x5C: return KEY_KP4;
        case 0x5D: return KEY_KP5;
        case 0x5E: return KEY_KP6;
        case 0x5F: return KEY_KP7;
        case 0x60: return KEY_KP8;
        case 0x61: return KEY_KP9;
        case 0x62: return KEY_KP0;
        case 0x63: return KEY_KPDOT;
        case 0xE0: return KEY_LEFTCTRL;
        case 0xE1: return KEY_LEFTSHIFT;
        case 0xE2: return KEY_LEFTALT;
        case 0xE3: return KEY_LEFTMETA;
        case 0xE4: return KEY_RIGHTCTRL;
        case 0xE5: return KEY_RIGHTSHIFT;
        case 0xE6: return KEY_RIGHTALT;
        case 0xE7: return KEY_RIGHTMETA;
        default: return 0;
    }
}

/* Отчёт клавиатуры -> события. rep/len - фактический отчёт.
   Generic-раскладка: модификаторы + массив кодов; boot: байт 0 + 6 кодов. */
static void hid_kbd_report(xdev_t *d, const uint8_t *rep, int len) {
    uint8_t mods = 0;
    uint8_t cur[32];
    memset(cur, 0, sizeof(cur));

    if (d->bootMode) {
        if (len < 8) return;
        mods = rep[0];
        for (int i = 0; i < 6; ++i) {
            uint8_t u = rep[2 + i];
            if (u) cur[u >> 3] |= (uint8_t)(1u << (u & 7));
        }
    } else if (d->parsed) {
        if (d->repId > 0 && (len < 1 || rep[0] != (uint8_t)d->repId)) return;
        if (d->modBit >= 0) mods = (uint8_t)get_bits(rep, len, d->modBit, 8);
        if (d->keyBit >= 0) {
            for (int i = 0; i < d->keyCount; ++i) {
                uint8_t u = (uint8_t)get_bits(rep, len, d->keyBit + i * d->keySize, d->keySize);
                if (u) cur[u >> 3] |= (uint8_t)(1u << (u & 7));
            }
        }
    } else {
        return;
    }

    for (int b = 0; b < 8; ++b)
        if (mods & (1u << b)) {
            uint8_t u = (uint8_t)(0xE0 + b);
            cur[u >> 3] |= (uint8_t)(1u << (u & 7));
        }

    for (int u = 1; u < 232; ++u) {
        bool now = (cur[u >> 3] >> (u & 7)) & 1u;
        bool was = (d->prevKeys[u >> 3] >> (u & 7)) & 1u;
        if (now == was) continue;
        uint16_t code = hid_usage_to_evdev((uint8_t)u);
        if (code) inout_push_event(d->inout, EV_KEY, code, now ? 1 : 0);
    }
    memcpy(d->prevKeys, cur, sizeof(cur));
    d->prevMods = mods;
    inout_push_event(d->inout, EV_SYN, SYN_REPORT, 0);
}

/* Отчёт мыши -> события */
static void hid_mouse_report(xdev_t *d, const uint8_t *rep, int len) {
    uint8_t btns = 0;
    int32_t dx = 0, dy = 0, wheel = 0;

    if (d->bootMode) {
        if (len < 3) return;
        btns = rep[0] & 7u;
        dx = (int8_t)rep[1];
        dy = (int8_t)rep[2];
        if (len >= 4) wheel = (int8_t)rep[3];
    } else if (d->parsed) {
        if (d->repId > 0 && (len < 1 || rep[0] != (uint8_t)d->repId)) return;
        if (d->btnBit >= 0) btns = (uint8_t)(get_bits(rep, len, d->btnBit, 8) & 7u);
        if (d->xBit >= 0) dx = d->xSigned ? get_signed(rep, len, d->xBit, d->xSize)
                                          : (int32_t)get_bits(rep, len, d->xBit, d->xSize);
        if (d->yBit >= 0) dy = d->ySigned ? get_signed(rep, len, d->yBit, d->ySize)
                                          : (int32_t)get_bits(rep, len, d->yBit, d->ySize);
        if (d->wBit >= 0) wheel = d->wSigned ? get_signed(rep, len, d->wBit, d->wSize)
                                             : (int32_t)get_bits(rep, len, d->wBit, d->wSize);
    } else {
        return;
    }

    static const uint16_t btnCodes[3] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
    for (int i = 0; i < 3; ++i) {
        bool now = (btns >> i) & 1u;
        bool was = (d->prevBtns >> i) & 1u;
        if (now != was) inout_push_event(d->inout, EV_KEY, btnCodes[i], now ? 1 : 0);
    }
    d->prevBtns = btns;
    if (dx) inout_push_event(d->inout, EV_REL, REL_X, dx);
    if (dy) inout_push_event(d->inout, EV_REL, REL_Y, dy);
    if (wheel) inout_push_event(d->inout, EV_REL, REL_WHEEL, wheel);
    inout_push_event(d->inout, EV_SYN, SYN_REPORT, 0);
}

/* inoutservice зовёт это при переключении Caps/Num/Scroll Lock.
   Реальную посылку в устройство делает поток xhci (ledsWant != ledsSent):
   колбэк может прийти из IRQ-контекста PS/2, а нам нужен свой поток. */
static int xhci_kbd_set_leds(inout_device_t *dev, uint8_t leds) {
    xdev_t *d = (xdev_t *)dev->priv;
    uint8_t hid = 0;
    if (leds & INOUT_MOD_NUMLOCK)    hid |= 1u;   /* HID LED bit0 = Num Lock   */
    if (leds & INOUT_MOD_CAPSLOCK)   hid |= 2u;   /* HID LED bit1 = Caps Lock  */
    if (leds & INOUT_MOD_SCROLLLOCK) hid |= 4u;   /* HID LED bit2 = Scroll     */
    d->ledsWant = hid;
    return 0;
}

/* Синхронизация LED всех клавиатур этого контроллера (поток xhci).
   SET_REPORT Output(0x0200), 1 байт, в ctrlbuf+2048 (после перечисления
   дескрипторы там больше не нужны). ledsSent=0xFF - форсирует первую. */
static void xhci_leds_sync(void) {
    for (int i = 0; i < g_ndev; ++i) {
        xdev_t *d = &g_dev[i];
        if (!d->used || d->hc != g_curHc || d->type != DEV_KBD) continue;
        if (d->ledsWant == d->ledsSent) continue;
        d->ctrlbuf[2048] = d->ledsWant;
        if (control_raw(d, 0x21, 0x09, 0x0200, (uint16_t)d->ifNum, 1, false,
                        d->ctrlPhys + 2048)) {
            d->ledsSent = d->ledsWant;
        } else {
            ep0_reset(d);
        }
    }
}

/* Событие передачи по HID-точке: отчёт обработчику + повторная постановка TRB */
static void handle_xfer(int c, const trb_t *ev, int cc) {
    (void)c;
    uint64_t p = ev->param;
    for (int i = 0; i < g_ndev; ++i) {
        xdev_t *d = &g_dev[i];
        if (!d->used || d->hc != g_curHc || !d->inout) continue;
        uint64_t lo = d->intRing.phys;
        uint64_t hi = lo + (uint64_t)RING_TRBS * sizeof(trb_t);
        if (p < lo || p >= hi) continue;

        if (cc == 1 || cc == 13) {   /* Success / Short Packet */
            uint32_t left = ev->status & 0xFFFFFFu;
            int got = d->reportLen - (int)(left <= (uint32_t)d->reportLen ? left : 0);
            if (got <= 0) got = d->reportLen;
            if (d->type == DEV_KBD) hid_kbd_report(d, d->report, got);
            else if (d->type == DEV_MOUSE) hid_mouse_report(d, d->report, got);
        }
        /* Перевыставляем точку приёма независимо от исхода */
        ring_push(&d->intRing, d->reportPhys, (uint32_t)d->reportLen,
                  (1u << 10) | (1u << 5) | (1u << 2));
        ring_doorbell((uint32_t)d->slot, (uint32_t)d->epDci);
        return;
    }
}

/* ========================================================================= */
/*  MSC: Bulk-Only Transport -> diskservice                                   */
/* ========================================================================= */

typedef struct {
    bool     present;
    int      hc, slot, rootPort;
    uint32_t route;
    int      inDci, outDci;
    int      ifNum;
    uint8_t  inEp, outEp;
    ring_t   inRing, outRing;
    uint8_t *data;  uint64_t dataPhys;
    uint8_t *cbw;   uint64_t cbwPhys;
    uint8_t *csw;   uint64_t cswPhys;
    uint32_t tag;
    uint32_t chunk;        /* секторов за одну команду BOT */
    uint32_t mps;
    uint64_t blocks;
    uint32_t blockSize;
    char     vendor[9], product[17];
    disk_t  *disk;
} xmsc_t;

static xmsc_t g_msc[MAX_MSC];
static xdev_t g_mscDev[MAX_MSC];   /* слоты MSC-устройств (не HID) */

/* Почтовый ящик дискового запроса: выставляет чужой поток, исполняет xhci. */
static volatile int      g_reqState = 0;   /* 0 idle, 1 запрос, 2 ок, 3 ошибка */
static volatile int      g_reqMsc   = -1;
static volatile uint32_t g_reqLba   = 0;
static volatile uint32_t g_reqCount = 0;
static volatile int      g_reqWrite = 0;
static volatile uint8_t *g_reqBuf   = NULL;
static volatile int      g_reqLock  = 0;

/* TRB цепочки данных (как pushData в ЫвакОС): режем по границам 64 КБ,
   TD Size - остаток в максимальных пакетах, IOC только на последнем. */
static void push_data(ring_t *ring, uint64_t phys, uint32_t len, uint32_t mps,
                      uint64_t *firstTrb, uint64_t *lastTrb) {
    *firstTrb = 0;
    do {
        uint32_t room = 0x10000u - (uint32_t)(phys & 0xFFFF);
        uint32_t n = len < room ? len : room;
        uint32_t left = len - n;
        uint32_t tdSize = mps ? (left + mps - 1) / mps : 0;
        if (tdSize > 31) tdSize = 31;
        uint32_t ctl = (1u << 10) | (1u << 2) | (left ? (1u << 4) : (1u << 5));
        *lastTrb = ring_push(ring, phys, n | (tdSize << 17), ctl);
        if (!*firstTrb) *firstTrb = *lastTrb;
        phys += n;
        len = left;
    } while (len);
}

static bool our_trb(const ring_t *ring, uint64_t first, uint64_t last, uint64_t p) {
    if (p < ring->phys || p >= ring->phys + (uint64_t)RING_TRBS * sizeof(trb_t)) return false;
    if (first <= last) return p >= first && p <= last;
    return p >= first || p <= last;
}

/* Bulk-передача с ожиданием именно нашего TD. Чужие события передачи
   (отчёты HID) уходят в handle_xfer попутно. -1 = таймаут. */
static int bulk_xfer(xmsc_t *m, ring_t *ring, int dci, uint64_t dataPhys, uint32_t len) {
    uint64_t firstTrb, lastTrb;
    push_data(ring, dataPhys, len, m->mps, &firstTrb, &lastTrb);
    ring_doorbell((uint32_t)m->slot, (uint32_t)dci);
    uint64_t t0 = now_ms();
    uint32_t spins = 0;
    for (;;) {
        trb_t *e = &g_evt[g_evtDeq];
        if ((e->control & 1u) == g_evtCcs) {
            trb_t cur = *e;
            if (++g_evtDeq == RING_TRBS) { g_evtDeq = 0; g_evtCcs ^= 1; }
            wr64(g_rt, 0x20 + 0x18, (g_evtPhys + (uint64_t)g_evtDeq * sizeof(trb_t)) | (1u << 3));
            int type = (int)((cur.control >> 10) & 0x3F);
            int cc = (int)((cur.status >> 24) & 0xFF);
            if (type == 32) {
                if (our_trb(ring, firstTrb, lastTrb, cur.param)) return cc;
                handle_xfer(g_curHc, &cur, cc);
            }
            continue;
        }
        if (now_ms() - t0 > 5000) return -1;
        if (spins < SPIN_BEFORE_SLEEP || !may_nap()) {
            ++spins;
            __asm__ volatile("pause");
        } else {
            sched_sleep_ms(1);
        }
    }
}

static bool xfer_ok(int cc) { return cc == 1 || cc == 13; }

/* Сброс bulk-точки после ошибки: Stop/Reset Endpoint по состоянию канала,
   Set TR Dequeue на текущую позицию, Clear Feature HALT (как clearBulk). */
static void clear_bulk(xmsc_t *m, ring_t *ring, int dci, uint8_t epAddr) {
    xdev_t *d = &g_mscDev[m - g_msc];
    trb_t ev;
    uint32_t state = ((uint32_t *)((uint8_t *)d->devctx + g_ctxSize * dci))[0] & 0x7;
    if (state == 2 || state == 4) {
        uint64_t cp = ring_push(&g_cmd, 0, 0, (14u << 10) | ((uint32_t)dci << 16) | ((uint32_t)m->slot << 24));
        ring_doorbell(0, 0);
        wait_event(&ev, 200, 33, cp);
    } else if (state == 1) {
        uint64_t cp = ring_push(&g_cmd, 0, 0, (15u << 10) | ((uint32_t)dci << 16) | ((uint32_t)m->slot << 24));
        ring_doorbell(0, 0);
        wait_event(&ev, 200, 33, cp);
    }
    uint64_t deq = ring->phys + (uint64_t)ring->enq * sizeof(trb_t);
    uint64_t cp = ring_push(&g_cmd, deq | ring->cycle, 0,
                            (16u << 10) | ((uint32_t)dci << 16) | ((uint32_t)m->slot << 24));
    ring_doorbell(0, 0);
    wait_event(&ev, 200, 33, cp);
    control(d, 0x02, 0x01, 0, epAddr, 0, false);   /* CLEAR_FEATURE ENDPOINT_HALT */
}

static void msc_reset(xmsc_t *m) {
    xdev_t *d = &g_mscDev[m - g_msc];
    control(d, 0x21, 0xFF, 0, (uint16_t)m->ifNum, 0, false);   /* MSC_RESET */
    clear_bulk(m, &m->inRing, m->inDci, m->inEp);
    clear_bulk(m, &m->outRing, m->outDci, m->outEp);
}

/* Одна BOT-команда: CBW, данные, CSW. dirIn: 1 - данные от устройства. */
static bool bot_cmd(xmsc_t *m, const uint8_t *cdb, int cdbLen, uint32_t dataLen, int dirIn) {
    uint8_t *c = m->cbw;
    memset(c, 0, 31);
    uint32_t tag = m->tag++;
    c[0] = 'U'; c[1] = 'S'; c[2] = 'B'; c[3] = 'C';
    c[4] = (uint8_t)tag; c[5] = (uint8_t)(tag >> 8); c[6] = (uint8_t)(tag >> 16); c[7] = (uint8_t)(tag >> 24);
    c[8] = (uint8_t)dataLen; c[9] = (uint8_t)(dataLen >> 8); c[10] = (uint8_t)(dataLen >> 16); c[11] = (uint8_t)(dataLen >> 24);
    c[12] = dirIn ? 0x80 : 0x00;
    c[13] = 0;
    c[14] = (uint8_t)cdbLen;
    for (int i = 0; i < cdbLen && i < 16; ++i) c[15 + i] = cdb[i];

    if (!xfer_ok(bulk_xfer(m, &m->outRing, m->outDci, m->cbwPhys, 31))) { msc_reset(m); return false; }
    if (dataLen) {
        int cc = dirIn ? bulk_xfer(m, &m->inRing, m->inDci, m->dataPhys, dataLen)
                       : bulk_xfer(m, &m->outRing, m->outDci, m->dataPhys, dataLen);
        if (cc == 6) {   /* Babble: точку чистим и идём за CSW */
            if (dirIn) clear_bulk(m, &m->inRing, m->inDci, m->inEp);
            else       clear_bulk(m, &m->outRing, m->outDci, m->outEp);
        } else if (!xfer_ok(cc)) { msc_reset(m); return false; }
    }
    int cc = bulk_xfer(m, &m->inRing, m->inDci, m->cswPhys, 13);
    if (cc == 6) {
        clear_bulk(m, &m->inRing, m->inDci, m->inEp);
        cc = bulk_xfer(m, &m->inRing, m->inDci, m->cswPhys, 13);
    }
    if (!xfer_ok(cc)) { msc_reset(m); return false; }
    uint8_t *s = m->csw;
    if (s[0] != 'U' || s[1] != 'S' || s[2] != 'B' || s[3] != 'S') { msc_reset(m); return false; }
    uint32_t rtag = (uint32_t)s[4] | ((uint32_t)s[5] << 8) | ((uint32_t)s[6] << 16) | ((uint32_t)s[7] << 24);
    if (rtag != tag) { msc_reset(m); return false; }
    if (s[12] == 2) { msc_reset(m); return false; }
    return s[12] == 0;
}

static int scsi_request_sense(xmsc_t *m) {
    uint8_t cdb[6] = { 0x03, 0, 0, 0, 18, 0 };
    if (!bot_cmd(m, cdb, 6, 18, 1)) return -1;
    return m->data[2] & 0x0F;
}

static bool scsi_test_unit_ready(xmsc_t *m) {
    uint8_t cdb[6] = { 0, 0, 0, 0, 0, 0 };
    return bot_cmd(m, cdb, 6, 0, 1);
}

static bool scsi_inquiry(xmsc_t *m) {
    uint8_t cdb[6] = { 0x12, 0, 0, 0, 36, 0 };
    if (!bot_cmd(m, cdb, 6, 36, 1)) return false;
    for (int i = 0; i < 8; ++i)  m->vendor[i]  = (m->data[8 + i] >= 32 && m->data[8 + i] < 127) ? (char)m->data[8 + i] : ' ';
    for (int i = 0; i < 16; ++i) m->product[i] = (m->data[16 + i] >= 32 && m->data[16 + i] < 127) ? (char)m->data[16 + i] : ' ';
    m->vendor[8] = 0; m->product[16] = 0;
    while (m->vendor[0] && m->vendor[strlen(m->vendor) - 1] == ' ') m->vendor[strlen(m->vendor) - 1] = 0;
    while (m->product[0] && m->product[strlen(m->product) - 1] == ' ') m->product[strlen(m->product) - 1] = 0;
    return true;
}

static bool scsi_read_capacity(xmsc_t *m) {
    uint8_t cdb[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    if (!bot_cmd(m, cdb, 10, 8, 1)) return false;
    uint32_t lastLba = ((uint32_t)m->data[0] << 24) | ((uint32_t)m->data[1] << 16) |
                       ((uint32_t)m->data[2] << 8) | m->data[3];
    uint32_t bs = ((uint32_t)m->data[4] << 24) | ((uint32_t)m->data[5] << 16) |
                  ((uint32_t)m->data[6] << 8) | m->data[7];
    m->blocks = (uint64_t)lastLba + 1;
    m->blockSize = bs ? bs : 512;
    return true;
}

static bool scsi_rw(xmsc_t *m, uint32_t lba, uint32_t n, bool write) {
    uint8_t op = write ? 0x2A : 0x28;
    uint8_t cdb[10];
    cdb[0] = op; cdb[1] = 0;
    cdb[2] = (uint8_t)(lba >> 24); cdb[3] = (uint8_t)(lba >> 16);
    cdb[4] = (uint8_t)(lba >> 8);  cdb[5] = (uint8_t)lba;
    cdb[6] = 0; cdb[7] = (uint8_t)(n >> 8); cdb[8] = (uint8_t)n; cdb[9] = 0;
    return bot_cmd(m, cdb, 10, n * 512, write ? 0 : 1);
}

/* Исполнение чанками через внутренний буфер (поток xhci). */
static bool usb_transfer(int idx, uint32_t lba, uint8_t *buf, uint32_t count, bool write) {
    xmsc_t *m = &g_msc[idx];
    if (!m->present || m->blockSize != 512) return false;
    while (count) {
        uint32_t n = count > m->chunk ? m->chunk : count;
        bool ok = false;
        for (int attempt = 0; attempt < 3 && !ok; ++attempt) {
            if (attempt) scsi_request_sense(m);
            if (write) { memcpy(m->data, buf, n * 512); ok = scsi_rw(m, lba, n, true); }
            else { ok = scsi_rw(m, lba, n, false); if (ok) memcpy(buf, m->data, n * 512); }
        }
        if (!ok) return false;
        lba += n; buf += n * 512; count -= n;
    }
    return true;
}

/* ---- diskservice: запросы чужих потоков через почтовый ящик ---- */

static int xhci_disk_rw(disk_t *disk, uint64_t lba, uint32_t count, void *buf, bool write) {
    (void)disk;
    int idx = -1;
    for (int i = 0; i < MAX_MSC; ++i) {
        if (g_msc[i].present && g_msc[i].disk == disk) { idx = i; break; }
    }
    if (idx < 0) return -1;
    if (lba + count > g_msc[idx].blocks) return -1;

    /* ждём, пока поток xhci встанет (может ещё перечислять) */
    uint64_t t0 = now_ms();
    while (!g_msc[idx].present && now_ms() - t0 < 15000) sched_sleep_ms(10);
    if (!g_msc[idx].present) return -1;

    uint32_t spins = 0;
    while (__sync_lock_test_and_set(&g_reqLock, 1)) {
        if (++spins > 100000) sched_sleep_ms(1);
    }
    g_reqMsc = idx;
    g_reqLba = (uint32_t)lba;
    g_reqCount = count;
    g_reqWrite = write ? 1 : 0;
    g_reqBuf = (uint8_t *)buf;
    __sync_synchronize();
    g_reqState = 1;
    while (g_reqState == 1) sched_sleep_ms(1);
    int ok = (g_reqState == 2);
    __sync_synchronize();
    g_reqState = 0;
    __sync_lock_release(&g_reqLock);
    return ok ? 0 : -1;
}

static int xhci_disk_read(disk_t *disk, uint64_t lba, uint32_t count, void *buf) {
    return xhci_disk_rw(disk, lba, count, buf, false);
}
static int xhci_disk_write(disk_t *disk, uint64_t lba, uint32_t count, const void *buf) {
    return xhci_disk_rw(disk, lba, count, (void *)buf, true);
}
static int xhci_disk_flush(disk_t *disk) { (void)disk; return 0; }

static const disk_ops_t g_xhci_disk_ops = {
    .read_blocks = xhci_disk_read,
    .write_blocks = xhci_disk_write,
    .flush = xhci_disk_flush,
};

/* Обслуживание почтового ящика (поток xhci, свой контроллер уже загружен) */
static void service_disk_mailbox(void) {
    if (g_reqState != 1) return;
    int idx = g_reqMsc;
    bool ok = false;
    if (idx >= 0 && idx < MAX_MSC && g_msc[idx].present)
        ok = usb_transfer(idx, g_reqLba, (uint8_t *)g_reqBuf, g_reqCount, g_reqWrite != 0);
    __sync_synchronize();
    g_reqState = ok ? 2 : 3;
}

/* Снятие MSC за отключённым портом */
static void msc_drop_route(int hc, int rootPort, uint32_t prefixRoute, int prefixTiers) {
    for (int i = 0; i < MAX_MSC; ++i) {
        xmsc_t *m = &g_msc[i];
        if (!m->present || m->hc != hc || m->rootPort != rootPort) continue;
        if (!route_under(m->route, prefixRoute, prefixTiers)) continue;
        if (m->disk) disk_unregister(m->disk);
        m->disk = NULL;
        m->present = false;
        xdev_t *d = &g_mscDev[i];
        if (d->slot) {
            release_dev(d);
        }
        kprintf(0, "[xhci] MSC отключён (порт %d)\r\n", rootPort);
    }
}

/* Настройка MSC-устройства: Configure Endpoint для bulk-точек, INQUIRY,
   TEST UNIT READY, READ CAPACITY, регистрация в diskservice. */
static void setup_msc(xdev_t *d, int rootPort, uint32_t route, uint32_t speed,
                      int bulkIn, int bulkInMps, int bulkOut, int bulkOutMps, int ifNum) {
    int idx = -1;
    for (int i = 0; i < MAX_MSC; ++i) if (!g_msc[i].present) { idx = i; break; }
    if (idx < 0) { kprintf(0, "[xhci] MSC: все слоты заняты\r\n"); return; }
    xmsc_t *m = &g_msc[idx];

    uint8_t *keepData = m->data; uint64_t keepDataPhys = m->dataPhys;
    uint8_t *keepCbw = m->cbw;   uint64_t keepCbwPhys = m->cbwPhys;
    uint8_t *keepCsw = m->csw;   uint64_t keepCswPhys = m->cswPhys;
    int keepChunk = (int)m->chunk;
    memset(m, 0, sizeof(*m));
    m->data = keepData; m->dataPhys = keepDataPhys;
    m->cbw = keepCbw;   m->cbwPhys = keepCbwPhys;
    m->csw = keepCsw;   m->cswPhys = keepCswPhys;
    if (keepChunk) m->chunk = (uint32_t)keepChunk;

    g_mscDev[idx] = *d;
    xdev_t *dev = &g_mscDev[idx];
    int inDci = bulkIn * 2 + 1, outDci = bulkOut * 2 + 0;
    ring_init(&m->inRing);
    ring_init(&m->outRing);

    control(dev, 0x00, 0x09, 1, 0, 0, false);   /* SET_CONFIGURATION 1 */

    memset(dev->inctx, 0, 4096);
    uint32_t *icc = (uint32_t *)dev->inctx;
    icc[1] = (1u << 0) | (1u << inDci) | (1u << outDci);
    uint32_t *sctx = (uint32_t *)(dev->inctx + g_ctxSize);
    int maxDci = inDci > outDci ? inDci : outDci;
    sctx[0] = ((uint32_t)maxDci << 27) | (speed << 20) | (route & 0xFFFFF);
    sctx[1] = ((uint32_t)rootPort << 16);
    uint32_t *ei = (uint32_t *)(dev->inctx + g_ctxSize * (inDci + 1));
    ei[1] = (6u << 3) | (3u << 1) | ((uint32_t)bulkInMps << 16);
    ei[4] = (uint32_t)bulkInMps;
    *(uint64_t *)((uint8_t *)ei + 8) = m->inRing.phys | 1;
    uint32_t *eo = (uint32_t *)(dev->inctx + g_ctxSize * (outDci + 1));
    eo[1] = (2u << 3) | (3u << 1) | ((uint32_t)bulkOutMps << 16);
    eo[4] = (uint32_t)bulkOutMps;
    *(uint64_t *)((uint8_t *)eo + 8) = m->outRing.phys | 1;

    trb_t ev;
    uint64_t cp = ring_push(&g_cmd, xhci_virt2phys(dev->inctx), 0,
                            (12u << 10) | ((uint32_t)dev->slot << 24));
    ring_doorbell(0, 0);
    if (wait_event(&ev, 500, 33, 0) != 1 || ev.param != cp) {
        kprintf(0, "[xhci] MSC: Configure Endpoint не прошла\r\n");
        return;
    }

    if (!m->data) {
        int gotSec = 0;
        uint64_t ph = 0;
        int want = speed >= 4 ? 2048 : 240;
        uint8_t *base = (uint8_t *)dma_big_below4g(want, &ph, &gotSec);
        if (!base) { kprintf(0, "[xhci] MSC: нет памяти под буфер\r\n"); return; }
        m->dataPhys = ph; m->data = base;
        m->chunk = (uint32_t)gotSec;
        m->cbw = (uint8_t *)dma_page_below4g(); m->cbwPhys = xhci_virt2phys(m->cbw);
        m->csw = (uint8_t *)dma_page_below4g(); m->cswPhys = xhci_virt2phys(m->csw);
        if (!m->cbw || !m->csw) return;
    }
    m->hc = g_curHc; m->slot = dev->slot; m->rootPort = rootPort; m->route = route;
    if (!m->chunk) m->chunk = speed >= 4 ? 2048 : 240;
    m->mps = (uint32_t)(bulkInMps > 0 ? bulkInMps : 512);
    m->inDci = inDci; m->outDci = outDci;
    m->ifNum = ifNum; m->inEp = (uint8_t)(0x80 | bulkIn); m->outEp = (uint8_t)bulkOut;
    m->tag = 1;

    for (int i = 0; i < 3; ++i) { if (scsi_inquiry(m)) break; scsi_request_sense(m); }
    bool ready = false, noMedia = false;
    for (int i = 0; i < 40 && !ready; ++i) {
        ready = scsi_test_unit_ready(m);
        if (ready) break;
        int key = scsi_request_sense(m);
        if (key == 2 && m->data[12] == 0x3A && i >= 2) { noMedia = true; break; }
        msleep(100);
    }
    if (noMedia) { kprintf(0, "[xhci] MSC: носителя нет, пропускаю\r\n"); return; }
    bool cap = false;
    for (int i = 0; i < 5 && !cap; ++i) {
        cap = scsi_read_capacity(m);
        if (!cap) { scsi_request_sense(m); msleep(50); }
    }
    if (!cap) { kprintf(0, "[xhci] MSC: READ CAPACITY не прошла\r\n"); return; }
    if (m->blockSize != 512) { kprintf(0, "[xhci] MSC: блок != 512, не поддержан\r\n"); return; }

    m->present = true;
    m->disk = disk_register(DISK_TYPE_USB, NULL, m->product[0] ? m->product : "USB Drive",
                            m->blocks, 512, &g_xhci_disk_ops, NULL);
    kprintf(0, "[xhci] >>> USB-НАКОПИТЕЛЬ: %s %s, %llu блоков по 512\r\n",
            m->vendor, m->product, (unsigned long long)m->blocks);
}

/* ========================================================================= */
/*  Перечисление устройств                                                    */
/* ========================================================================= */

typedef struct { int ep, mps, ifNo, proto, sub, repLen; } hid_if_t;

/* Подготовка одного HID-интерфейса: тип (KBD/MOUSE/0), Configure Endpoint,
   регистрация в inoutservice, постановка приёма отчётов.
   base - запись-слот (для вторичных интерфейсов общая с основным). */
static int setup_hid_iface(xdev_t *base, xdev_t *d, const hid_if_t *h,
                           int rootPort, uint32_t route, uint32_t speed,
                           int parentSlot, int parentPort, int maxDciSoFar) {
    d->slot = base->slot;
    d->hc = g_curHc;
    d->rootPort = rootPort;
    d->route = route;
    d->vid = base->vid; d->pid = base->pid;
    d->epDci = h->ep * 2 + 1;
    d->ifNum = h->ifNo;
    d->ledsSent = 0xFF;
    d->ledsWant = 0;
    d->repId = -1;
    d->modBit = d->keyBit = d->xBit = d->yBit = d->wBit = d->btnBit = -1;

    int detType = DEV_NONE;
    if (h->repLen > 0 && h->repLen <= 4096) {
        if (control(base, 0x81, 0x06, 0x2200, (uint16_t)h->ifNo, (uint16_t)h->repLen, true)) {
            detType = hid_parse_layout(d, base->ctrlbuf, h->repLen);
        }
    }
    if (detType == DEV_NONE && h->sub == 1 && (h->proto == 1 || h->proto == 2)) {
        detType = (h->proto == 1) ? DEV_KBD : DEV_MOUSE;
        d->bootMode = true;
    }
    if (detType == DEV_NONE) return DEV_NONE;

    /* Boot-протокол для загрузочных интерфейсов, иначе Report */
    if (h->sub == 1) control(base, 0x21, 0x0B, 1, (uint16_t)h->ifNo, 0, false);
    else control(base, 0x21, 0x0B, 0, (uint16_t)h->ifNo, 0, false);
    control(base, 0x21, 0x0A, 0, (uint16_t)h->ifNo, 0, false);   /* SET_IDLE 0 */

    d->type = detType;
    d->reportLen = (h->mps > 0 && h->mps <= 1024) ? h->mps : 8;
    if (d->bootMode) d->reportLen = (detType == DEV_KBD) ? 8 : 4;
    if (!d->secondary) {
        d->report = base->ctrlbuf;
        d->reportPhys = base->ctrlPhys;
    } else {
        d->report = (uint8_t *)dma_page_below4g();
        if (!d->report) return DEV_NONE;
        d->reportPhys = xhci_virt2phys(d->report);
    }
    ring_init(&d->intRing);

    /* Configure Endpoint для этого интерфейса (контекст общий со слотом) */
    int maxDci = d->epDci > maxDciSoFar ? d->epDci : maxDciSoFar;
    memset(base->inctx, 0, 4096);
    uint32_t *icc = (uint32_t *)base->inctx;
    icc[1] = (1u << 0) | (1u << d->epDci);
    if (d->secondary) {
        /* уже настроенные точки слота не сбрасываем: слот-контекст общий,
           контроллер берёт из Input Context только помеченные endpoint'ы;
           предыдущие endpoint-контексты остаются в device-контексте */
    }
    uint32_t *sctx = (uint32_t *)(base->inctx + g_ctxSize);
    sctx[0] = ((uint32_t)maxDci << 27) | (speed << 20) | (route & 0xFFFFF);
    sctx[1] = ((uint32_t)rootPort << 16);
    if (parentSlot && (speed == 1 || speed == 2))
        sctx[2] = ((uint32_t)parentSlot & 0xFF) | (((uint32_t)parentPort & 0xFF) << 8);
    uint8_t *epc = base->inctx + g_ctxSize * (d->epDci + 1);
    uint32_t *ec = (uint32_t *)epc;
    ec[1] = (7u << 3) | (3u << 1) | ((uint32_t)h->mps << 16);
    ec[0] = (3u << 16);
    ec[4] = (uint32_t)h->mps | ((uint32_t)h->mps << 16);
    *(uint64_t *)(epc + 8) = d->intRing.phys | 1;

    trb_t ev;
    uint64_t cp = ring_push(&g_cmd, xhci_virt2phys(base->inctx), 0,
                            (12u << 10) | ((uint32_t)base->slot << 24));
    ring_doorbell(0, 0);
    if (wait_event(&ev, 500, 33, 0) != 1 || ev.param != cp) {
        kprintf(0, "[xhci] HID: Configure Endpoint иф %d не прошла\r\n", h->ifNo);
        return DEV_NONE;
    }

    /* Регистрация в сервисе ввода */
    if (detType == DEV_KBD) {
        d->inout = inout_device_register(INOUT_DEV_KEYBOARD, "USB HID Keyboard", d);
        if (d->inout) d->inout->set_leds = xhci_kbd_set_leds;
    } else {
        d->inout = inout_device_register(INOUT_DEV_MOUSE, "USB HID Mouse", d);
    }
    if (!d->inout) return DEV_NONE;

    d->used = true;
    ring_push(&d->intRing, d->reportPhys, (uint32_t)d->reportLen,
              (1u << 10) | (1u << 5) | (1u << 2));
    ring_doorbell((uint32_t)d->slot, (uint32_t)d->epDci);
    kprintf(0, "[xhci] >>> %s: %04x:%04x иф %d%s\r\n",
            detType == DEV_KBD ? "КЛАВИАТУРА" : "МЫШЬ", d->vid, d->pid, h->ifNo,
            d->bootMode ? " (boot)" : " (report)");
    return detType;
}

static void xhci_setup_hub(xdev_t *h, int rootPort, uint32_t route,
                           uint32_t speed, int tier);

/* Перечислить устройство на порту (корневом или за хабом) */
static void enum_device(int rootPort, uint32_t route, int parentSlot, int parentPort,
                        uint32_t speed, int tier) {
    if (g_ndev >= MAX_DEV || tier > 6) return;

    xdev_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    if (!address_device(&tmp, rootPort, route, parentSlot, parentPort, speed)) {
        kprintf(0, "[xhci] адрес устройства на порту %d не прошёл\r\n", rootPort);
        release_dev(&tmp);
        return;
    }

    if (!control(&tmp, 0x80, 0x06, 0x0100, 0, 8, true)) { release_dev(&tmp); return; }
    /* SuperSpeed: bMaxPacketSize0 - степень двойки (9 = 512) */
    uint8_t raw0 = tmp.ctrlbuf[7];
    uint32_t mps0 = speed >= 4 ? (raw0 <= 15 ? (1u << raw0) : 512u) : (raw0 ? (uint32_t)raw0 : 8u);
    if (mps0 != port_speed_to_mps(speed)) {
        memset(tmp.inctx, 0, 4096);
        uint32_t *icc2 = (uint32_t *)tmp.inctx;
        icc2[1] = (1u << 1);
        uint8_t *ep0c = tmp.inctx + g_ctxSize * 2;
        uint32_t *e0c = (uint32_t *)ep0c;
        e0c[1] = (4u << 3) | (3u << 1) | (mps0 << 16);
        *(uint64_t *)(ep0c + 8) = tmp.epRing.phys | 1;
        trb_t ev2;
        ring_push(&g_cmd, xhci_virt2phys(tmp.inctx), 0, (13u << 10) | ((uint32_t)tmp.slot << 24));
        ring_doorbell(0, 0);
        wait_event(&ev2, 500, 33, 0);
    }

    int numCfg = 1;
    if (control(&tmp, 0x80, 0x06, 0x0100, 0, 18, true)) {
        tmp.vid = (uint16_t)(tmp.ctrlbuf[8] | (tmp.ctrlbuf[9] << 8));
        tmp.pid = (uint16_t)(tmp.ctrlbuf[10] | (tmp.ctrlbuf[11] << 8));
        numCfg = tmp.ctrlbuf[17] ? tmp.ctrlbuf[17] : 1;
    }
    (void)numCfg;
    if (!control(&tmp, 0x80, 0x06, 0x0200, 0, 9, true)) { release_dev(&tmp); return; }
    int total = tmp.ctrlbuf[2] | (tmp.ctrlbuf[3] << 8);
    uint8_t cfgValue = tmp.ctrlbuf[5] ? tmp.ctrlbuf[5] : 1;
    if (total < 9) total = 9;
    if (total > 4096) total = 4096;
    if (!control(&tmp, 0x80, 0x06, 0x0200, 0, (uint16_t)total, true)) { release_dev(&tmp); return; }
    uint8_t *cfg = tmp.ctrlbuf;

    bool isHub = false, curIfMsc = false, foundMsc = false;
    int mscIn = 0, mscInMps = 512, mscOut = 0, mscOutMps = 512, mscIf = 0;
    hid_if_t hids[6];
    int nHid = 0;
    int curCls = 0, curIfHid = 0, curProto = 0, curSub = 0, curRepLen = 0;
    bool inHid = false;

    for (int i = 0; i + 1 < total; ) {
        uint8_t lenD = cfg[i], typeD = cfg[i + 1];
        if (lenD == 0) { ++i; continue; }
        if (i + lenD > total) break;
        if (typeD == 0x04) {                    /* Interface */
            uint8_t cls = cfg[i + 5], sub = cfg[i + 6], pro = cfg[i + 7];
            if (cfg[i + 3] == 0 && cls == 9) isHub = true;
            inHid = (cls == 3);
            curIfMsc = (cls == 8 && sub == 6 && pro == 0x50);
            if (curIfMsc && !foundMsc) mscIf = cfg[i + 2];
            if (curIfMsc) foundMsc = true;
            curCls = cls; (void)curCls;
            if (inHid) { curProto = pro; curIfHid = cfg[i + 2]; curSub = sub; curRepLen = 0; }
        } else if (typeD == 0x21 && inHid) {    /* HID descriptor */
            if (lenD >= 9) curRepLen = cfg[i + 7] | (cfg[i + 8] << 8);
        } else if (typeD == 0x05) {             /* Endpoint */
            uint8_t ea = cfg[i + 2], attr = cfg[i + 3];
            uint16_t mps = (uint16_t)(cfg[i + 4] | (cfg[i + 5] << 8));
            if (inHid && (ea & 0x80) && (attr & 3) == 3 && nHid < 6 &&
                (!nHid || hids[nHid - 1].ifNo != curIfHid))
                hids[nHid++] = (hid_if_t){ ea & 0x0F, mps, curIfHid, curProto, curSub, curRepLen };
            if (curIfMsc && (attr & 3) == 2) {
                if (ea & 0x80) { mscIn = ea & 0x0F; mscInMps = mps; }
                else           { mscOut = ea & 0x0F; mscOutMps = mps; }
            }
        }
        i += lenD;
    }
    (void)curIfHid; (void)isHub;

    if (foundMsc && mscIn && mscOut) {
        setup_msc(&tmp, rootPort, route, speed, mscIn, mscInMps, mscOut, mscOutMps, mscIf);
        return;
    }
    if (isHub) {
        xhci_setup_hub(&tmp, rootPort, route, speed, tier);
        return;
    }
    if (!nHid) {
        kprintf(0, "[xhci] пропуск: драйвера нет (%04x:%04x)\r\n", tmp.vid, tmp.pid);
        release_dev(&tmp);
        return;
    }

    control(&tmp, 0x00, 0x09, cfgValue, 0, 0, false);   /* SET_CONFIGURATION */

    /* Главный интерфейс - первый в размещении; остальные - вторичные с тем
       же слотом (как в ЫвакОС для составных устройств). */
    tmp.hc = g_curHc; tmp.rootPort = rootPort; tmp.route = route;
    int maxDci = 1;
    bool primaryDone = false;
    for (int k = 0; k < nHid; ++k) {
        xdev_t *d;
        if (!primaryDone) {
            d = &g_dev[g_ndev];
            *d = tmp;
            d->secondary = false;
        } else {
            if (g_ndev >= MAX_DEV) break;
            d = &g_dev[g_ndev];
            memset(d, 0, sizeof(*d));
            d->secondary = true;
            d->devctx = tmp.devctx; d->inctx = tmp.inctx;
            d->ctrlbuf = tmp.ctrlbuf; d->ctrlPhys = tmp.ctrlPhys;
            d->epRing = tmp.epRing;
            d->vid = tmp.vid; d->pid = tmp.pid;
        }
        int t = setup_hid_iface(&tmp, d, &hids[k], rootPort, route, speed,
                                parentSlot, parentPort, maxDci);
        if (t != DEV_NONE) {
            if (d->epDci > maxDci) maxDci = d->epDci;
            ++g_ndev;
            primaryDone = true;
            /* tmp теперь принадлежит записи; вторичным нужны только указатели выше */
            tmp = *d;
        } else {
            if (d->secondary) {
                /* вторичный не удался: освободить только его кольцо/буфер */
                free_page(d->intRing.trb);
                free_page(d->report);
                memset(d, 0, sizeof(*d));
            }
        }
    }
    if (!primaryDone) release_dev(&tmp);
}

/* ========================================================================= */
/*  Хабы                                                                      */
/* ========================================================================= */

static void hub_clear_changes(xhub_t *hb, int p, uint16_t chg) {
    xdev_t *h = &hb->dev;
    if (chg & (1u << 0)) control(h, 0x23, 0x01, 16, (uint16_t)p, 0, false);
    if (chg & (1u << 3)) control(h, 0x23, 0x01, 19, (uint16_t)p, 0, false);
    if (chg & (1u << 4)) control(h, 0x23, 0x01, 20, (uint16_t)p, 0, false);
    if (hb->ss) {
        if (chg & (1u << 5)) control(h, 0x23, 0x01, 29, (uint16_t)p, 0, false);
        if (chg & (1u << 6)) control(h, 0x23, 0x01, 25, (uint16_t)p, 0, false);
        if (chg & (1u << 7)) control(h, 0x23, 0x01, 26, (uint16_t)p, 0, false);
    } else {
        if (chg & (1u << 1)) control(h, 0x23, 0x01, 17, (uint16_t)p, 0, false);
        if (chg & (1u << 2)) control(h, 0x23, 0x01, 18, (uint16_t)p, 0, false);
    }
}

static bool hub_port_status(xhub_t *hb, int p, uint16_t *st, uint16_t *chg) {
    xdev_t *h = &hb->dev;
    if (!control(h, 0xA3, 0x00, 0, (uint16_t)p, 4, true)) return false;
    *st = (uint16_t)(h->ctrlbuf[0] | (h->ctrlbuf[1] << 8));
    *chg = (uint16_t)(h->ctrlbuf[2] | (h->ctrlbuf[3] << 8));
    return true;
}

/* Один порт хаба: новое устройство или снятие отключённого */
static bool hub_port(xhub_t *hb, int p) {
    uint16_t st = 0, chg = 0;
    if (!hub_port_status(hb, p, &st, &chg)) return false;
    uint16_t bit = (uint16_t)(1u << p);
    bool conn = (st & 1u) != 0;
    uint32_t prefixRoute = hb->route | ((uint32_t)p << (4 * (hb->tier - 1)));

    if ((hb->live & bit) && (!conn || (chg & 1u))) {
        kprintf(0, "[xhci] хаб порт %d: устройство ушло\r\n", p);
        drop_behind(hb->hc, hb->rootPort, prefixRoute, hb->tier);
        hb->live &= (uint16_t)~bit;
    }
    if (chg) hub_clear_changes(hb, p, chg);
    if (!conn) { hb->tries[p] = 0; return true; }
    if ((hb->live & bit) || hb->tries[p] >= 5 || g_ndev >= MAX_DEV) return true;
    if (hb->fails[p] >= 6) return true;

    uint32_t pls = (st >> 5) & 0xF;
    bool warm = hb->ss && (pls == 6 || pls == 10 || hb->tries[p] >= 2);
    control(&hb->dev, 0x23, 0x03, warm ? 28 : 4, (uint16_t)p, 0, false);
    bool ok = false;
    for (int i = 0; i < 50; ++i) {
        msleep(10);
        if (!hub_port_status(hb, p, &st, &chg)) break;
        if ((st & 2u) && !(st & (1u << 4))) { ok = true; break; }
    }
    if (chg) hub_clear_changes(hb, p, chg);
    if (!ok) { ++hb->tries[p]; return true; }

    uint32_t dspeed = hb->ss ? 4 : (st & (1u << 10)) ? 3 : ((st & (1u << 9)) ? 2 : 1);
    msleep(hb->ss ? 20 : 30);
    int ttSlot = (hb->speed == 3) ? hb->dev.slot : 0;
    int before = g_ndev;
    enum_device(hb->rootPort, prefixRoute, ttSlot, p, dspeed, hb->tier + 1);
    if (g_ndev > before) { hb->live |= bit; hb->tries[p] = 0; }
    else { ++hb->tries[p]; ++hb->fails[p]; }
    return true;
}

static void xhci_setup_hub(xdev_t *h, int rootPort, uint32_t route, uint32_t speed, int tier) {
    bool ss = speed >= 4;
    if (!control(h, 0x00, 0x09, 1, 0, 0, false)) { /* конфиг может и не пройти */ }
    uint16_t dtype = ss ? 0x2A00 : 0x2900;
    uint16_t dlen = ss ? 12 : 8;
    if (!control(h, 0xA0, 0x06, dtype, 0, dlen, true)) {
        ss = !ss;
        dtype = ss ? 0x2A00 : 0x2900;
        dlen = ss ? 12 : 8;
        if (!control(h, 0xA0, 0x06, dtype, 0, dlen, true)) {
            release_dev(h);
            return;
        }
    }
    int nports = h->ctrlbuf[2];
    int pwrGood = (int)h->ctrlbuf[5] * 2;
    if (nports < 1 || nports > 15) { release_dev(h); return; }

    memset(h->inctx, 0, 4096);
    uint32_t *icc = (uint32_t *)h->inctx;
    icc[1] = (1u << 0);
    uint32_t *sctx = (uint32_t *)(h->inctx + g_ctxSize);
    sctx[0] = (1u << 27) | (speed << 20) | (route & 0xFFFFF) | (1u << 26);
    sctx[1] = ((uint32_t)rootPort << 16) | ((uint32_t)nports << 24);

    trb_t ev;
    uint64_t cp = ring_push(&g_cmd, xhci_virt2phys(h->inctx), 0,
                            (12u << 10) | ((uint32_t)h->slot << 24));
    ring_doorbell(0, 0);
    if (wait_event(&ev, 500, 33, 0) != 1 || ev.param != cp) { release_dev(h); return; }

    if (ss) control(h, 0x20, 12, (uint16_t)(tier - 1), 0, 0, false);   /* SET_HUB_DEPTH */

    for (int p = 1; p <= nports; ++p)
        control(h, 0x23, 0x03, 8, (uint16_t)p, 0, false);              /* PORT_POWER */
    msleep(pwrGood > 100 ? (uint64_t)pwrGood : 100);

    xhub_t *hb = NULL;
    for (int i = 0; i < MAX_HUB; ++i) if (!g_hub[i].used) { hb = &g_hub[i]; break; }
    if (!hb) {
        /* таблицы нет: обойдём порты один раз временной записью */
        static xhub_t localHub;
        memset(&localHub, 0, sizeof(localHub));
        hb = &localHub;
    }
    memset(hb, 0, sizeof(*hb));
    hb->used = true;
    hb->dev = *h;
    hb->hc = g_curHc; hb->rootPort = rootPort; hb->tier = tier; hb->nports = nports;
    hb->route = route; hb->speed = speed; hb->ss = ss;
    kprintf(0, "[xhci] хаб%s: портов %d (корень %d, уровень %d)\r\n",
            ss ? " USB 3.0" : "", nports, rootPort, tier);
    for (int p = 1; p <= nports && g_ndev < MAX_DEV; ++p) hub_port(hb, p);
}

/* ========================================================================= */
/*  Корневые порты                                                            */
/* ========================================================================= */

static void setup_port(int port, bool retry) {
    uint64_t psoff = 0x400 + (uint64_t)(port - 1) * 0x10;
    uint32_t sc = rd32(g_op, psoff);
    if (!(sc & 1u)) return;

    uint32_t pls = (sc >> 5) & 0xF;
    if (pls == 6 || pls == 10) {   /* SS.Inactive/Compliance: тёплый сброс */
        wr32(g_op, psoff, (sc & 0x0E00C3E0u) | (1u << 31));
        for (int i = 0; i < 100; ++i) { if (rd32(g_op, psoff) & (1u << 19)) break; msleep(2); }
        sc = rd32(g_op, psoff);
        wr32(g_op, psoff, (sc & 0x0E00C3E0u) | 0x00FE0000u);
        sc = rd32(g_op, psoff);
    }

    if (!(sc & (1u << 1)) || retry) {
        wr32(g_op, psoff, (sc & 0x0E00C3E0u) | (1u << 4));   /* PORT_RESET */
        for (int i = 0; i < 150; ++i) { if ((rd32(g_op, psoff) & 0x12u) == 0x02u) break; msleep(2); }
        msleep(20);
        sc = rd32(g_op, psoff);
        wr32(g_op, psoff, (sc & 0x0E00C3E0u) | (sc & 0x00FE0000u));
        sc = rd32(g_op, psoff);
    }
    if (!(sc & (1u << 1))) {
        kprintf(0, "[xhci] порт %d: не включился, PORTSC %08x\r\n", port, sc);
        return;
    }
    uint32_t speed = (sc >> 10) & 0xF;
    kprintf(0, "[xhci] порт %d: устройство, скорость %u\r\n", port, speed);
    enum_device(port, 0, 0, 0, speed, 1);
}

static void scan_roots(void) {
    for (int p = 1; p <= g_maxPorts; ++p) {
        uint32_t sc = rd32(g_op, 0x400 + (uint64_t)(p - 1) * 0x10);
        if (sc & 1u) setup_port(p, false);
        g_portDone[p] = true;
    }
}

/* Периодический опрос корневых портов: подключения/отключения на лету */
static void poll_root_ports(void) {
    hc_t *h = &g_hc[g_curHc];
    for (int p = 1; p <= g_maxPorts; ++p) {
        uint64_t psoff = 0x400 + (uint64_t)(p - 1) * 0x10;
        uint32_t sc = rd32(g_op, psoff);
        int conn = (sc & 1u) ? 1 : 0;
        if (conn && !h->portState[p]) {
            h->portState[p] = 1;
            g_portDone[p] = false;
            setup_port(p, true);
            g_portDone[p] = true;
        } else if (!conn && h->portState[p]) {
            h->portState[p] = 0;
            drop_behind(g_curHc, p, 0, 0);
        }
        /* Снять биты изменений, иначе часть контроллеров молчит дальше */
        if (sc & 0x00FE0000u)
            wr32(g_op, psoff, (sc & 0x0E00C3E0u) | (sc & 0x00FE0000u));
    }
}

/* ========================================================================= */
/*  Инициализация контроллера и поток обслуживания                            */
/* ========================================================================= */

static bool init_one_hc(device_t *dev, int idx) {
    g_curHc = idx;
    for (int p = 0; p < 256; ++p) g_portDone[p] = false;

    /* Bus Master + Memory Space */
    uint32_t cmd = pci_cfg_read32(dev->bus_num, dev->slot, dev->func, 0x04);
    pci_cfg_write32(dev->bus_num, dev->slot, dev->func, 0x04, cmd | 0x06u);

    route_intel_ports(dev);

    uint64_t bar = pci_bar_address(dev, 0);
    if (!bar) return false;
    g_cap = (volatile uint8_t *)vmm_map_mmio(bar, 0x10000,
        PTE_PRESENT | PTE_WRITABLE | PTE_NX | PTE_CACHE_DISABLE | PTE_WRITE_THROUGH);
    if (!g_cap) return false;

    uint8_t capLen = (uint8_t)(rd32(g_cap, 0) & 0xFF);
    uint32_t hcs1 = rd32(g_cap, 0x04);
    uint32_t hcc1 = rd32(g_cap, 0x10);
    g_maxPorts = (int)((hcs1 >> 24) & 0xFF);
    g_ctxSize = (hcc1 & (1u << 2)) ? 64 : 32;
    g_op = g_cap + capLen;
    g_rt = g_cap + (rd32(g_cap, 0x18) & ~0x1Fu);
    g_db = (volatile uint32_t *)(g_cap + (rd32(g_cap, 0x14) & ~0x3u));
    kprintf(0, "[xhci] HCCPARAMS %08x, портов %d, контекст %d\r\n",
            hcc1, g_maxPorts, g_ctxSize);

    bios_handoff();

    wr32(g_op, 0x00, rd32(g_op, 0x00) & ~1u);                    /* остановить */
    for (int i = 0; i < 100; ++i) { if (rd32(g_op, 0x04) & 1u) break; msleep(2); }
    wr32(g_op, 0x00, rd32(g_op, 0x00) | (1u << 1));              /* сброс контроллера */
    for (int i = 0; i < 200; ++i) {
        if (!(rd32(g_op, 0x00) & (1u << 1)) && !(rd32(g_op, 0x04) & (1u << 11))) break;
        msleep(2);
    }

    int maxSlots = (int)(hcs1 & 0xFF);
    wr32(g_op, 0x38, (uint32_t)maxSlots);                       /* CONFIG */

    g_dcbaa = (uint64_t *)dma_page_below4g();
    if (!g_dcbaa) return false;

    uint32_t hcs2 = rd32(g_cap, 0x08);
    int spb = (int)(((hcs2 >> 27) & 0x1F) | (((hcs2 >> 21) & 0x1F) << 5));
    if (spb > 0) {
        uint64_t *arr = (uint64_t *)dma_page_below4g();
        for (int i = 0; i < spb && i < 512; ++i) {
            void *pg = dma_page_below4g();
            arr[i] = pg ? xhci_virt2phys(pg) : 0;
        }
        g_dcbaa[0] = xhci_virt2phys(arr);
    }
    wr64(g_op, 0x30, xhci_virt2phys(g_dcbaa));                  /* DCBAAP */

    ring_init(&g_cmd);
    wr64(g_op, 0x18, g_cmd.phys | 1);                           /* CRCR */

    void *ev = dma_page_below4g();
    g_evt = (trb_t *)ev; g_evtPhys = xhci_virt2phys(ev);
    g_evtDeq = 0; g_evtCcs = 1;
    uint64_t *erst = (uint64_t *)dma_page_below4g();
    erst[0] = g_evtPhys; erst[1] = RING_TRBS;
    wr32(g_rt, 0x20 + 0x08, 1);                                 /* ERSTSZ */
    wr64(g_rt, 0x20 + 0x18, g_evtPhys);                         /* ERDP */
    wr64(g_rt, 0x20 + 0x10, xhci_virt2phys(erst));              /* ERSTBA */
    wr32(g_rt, 0x20 + 0x00, 0x2);                               /* IMAN: IP clear, IE=0 (опрос) */

    wr32(g_op, 0x00, rd32(g_op, 0x00) | 1u | (1u << 2));        /* Run + INTE */
    msleep(100);

    kprintf(0, "[xhci] контроллер %d: портов %d, скан...\r\n", idx, g_maxPorts);
    scan_roots();

    /* Накопителя нет, а устройства на портах есть: второй заход */
    bool anyDisk = false;
    for (int i = 0; i < MAX_MSC; ++i) if (g_msc[i].present && g_msc[i].hc == idx) anyDisk = true;
    if (!anyDisk) {
        for (int p = 1; p <= g_maxPorts; ++p) {
            uint32_t sc = rd32(g_op, 0x400 + (uint64_t)(p - 1) * 0x10);
            if (!(sc & 1u)) continue;
            bool busy = false;
            for (int i = 0; i < g_ndev; ++i)
                if (g_dev[i].hc == idx && g_dev[i].rootPort == p) busy = true;
            if (busy) continue;
            g_portDone[p] = false;
        }
        bool again = false;
        for (int p = 1; p <= g_maxPorts; ++p)
            if ((rd32(g_op, 0x400 + (uint64_t)(p - 1) * 0x10) & 1u) && !g_portDone[p]) again = true;
        if (again) { msleep(200); scan_roots(); }
    }

    save_hc(idx);
    return true;
}

static void xhci_thread(void *arg) {
    (void)arg;
    thread_t *cur = sched_get_current();
    if (cur) g_ownerTid = cur->tid;

    /* Найти и поднять все xHCI-контроллеры из списка устройств drvm */
    int n = 0;
    extern device_t drvs[DRV_DEVICES_MAX_COUNT];
    for (int i = 0; i < DRV_DEVICES_MAX_COUNT && n < MAX_HC; ++i) {
        device_t *d = &drvs[i];
        if (d->bus != BUS_PCI) continue;
        if (!(d->class_code == 0x0C && d->subclass == 0x03 && d->prog_if == 0x30)) continue;
        if (init_one_hc(d, n)) ++n;
    }
    g_nhc = n;
    kprintf(0, "[xhci] поток: контроллеров %d, устройств %d\r\n", g_nhc, g_ndev);
    if (g_nhc == 0) sched_thread_exit();

    uint64_t lastPoll = now_ms();
    for (;;) {
        bool worked = false;
        for (int hc = 0; hc < g_nhc; ++hc) {
            load_hc(hc);
            int before = g_evtDeq;
            pump_events();
            if (g_evtDeq != before) worked = true;
            if (g_reqState == 1 && g_reqMsc >= 0 && g_msc[g_reqMsc].hc == hc) {
                service_disk_mailbox();
                worked = true;
            }
            xhci_leds_sync();
        }
        uint64_t now = now_ms();
        if (now - lastPoll >= 250) {
            lastPoll = now;
            for (int hc = 0; hc < g_nhc; ++hc) {
                load_hc(hc);
                poll_root_ports();
                for (int i = 0; i < MAX_HUB; ++i) {
                    if (!g_hub[i].used || g_hub[i].hc != hc) continue;
                    for (int p = 1; p <= g_hub[i].nports; ++p) {
                        if (g_hub[i].fails[p] < 6) hub_port(&g_hub[i], p);
                    }
                }
            }
            worked = true;
        }
        if (!worked) sched_sleep_ms(1);
    }
}

/* ========================================================================= */
/*  Регистрация драйвера в drvm                                               */
/* ========================================================================= */

static int xhci_probe(device_t *dev) {
    (void)dev;
    return 0;   /* вся работа - в потоке xhci_thread (длинные ожидания) */
}

static int xhci_start(device_t *dev) {
    (void)dev;
    return 0;
}

static const struct driver_ops g_xhci_ops = {
    .probe = xhci_probe,
    .start = xhci_start,
    .stop = NULL,
    .remove = NULL,
};

static driver_t g_xhci_driver = {
    .name = "xhci",
    .vendor_id = 0,
    .product_id = 0,
    .class_code = 0x0C,
    .subclass = 0x03,
    .prog_if = 0x30,
    .bus = BUS_PCI,
    .type = DEV_TYPE_XHCI,
    .ops = &g_xhci_ops,
};

void xhci_driver_register(void) {
    register_driver(&g_xhci_driver);
    sched_spawn(xhci_thread, NULL, 0);
}
