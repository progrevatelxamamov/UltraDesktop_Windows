/*
 *
 * Copyright (C) 2010 Patrick Georgi
 * Copyright (C) 2013 secunet Security Networks AG
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/* ===================================================================== */
/* Адаптация под UltraDesktop: ядро xHCI из libpayload (coreboot),     */
/* BSD-3-Clause выше. Замены против оригинала:                        */
/*  - модель устройств/памяти/PCI - шимы на drvm/pmm/inoutservice;    */
/*  - generic-слой usb.c (usbdev_t) сведён к минимальным структурам;  */
/*  - root hub: прямые функции портов вместо generic_hub;            */
/*  - классы HID/MSC, опрос портов и поток - ниже в этом файле.    */
/* ===================================================================== */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <inttypes.h>
#include <string.h>
#include <memory.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/malloc.h>
#include <drv/drvm.h>
#include <drv/xhci.h>
#include <scheduler/scheduler.h>
#include <io.h>
#include <services/inoutservice.h>
#include <services/diskservice.h>
#include <stb.h>

/* --- Шим libpayload (usb.h/xhci_private.h/free) под UltraDesktop --- */

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint32_t pcidev_t;

#ifndef __packed
#define __packed __attribute__((packed))
#endif
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#define read32(p) (*(volatile u32 *)(p))
#define wmb() __asm__ volatile("mfence" ::: "memory")

#ifdef XHCI_DEBUG
#define usb_debug(fmt, ...) kprintf(0, "[xhci] " fmt, ##__VA_ARGS__)
#else
#define usb_debug(...) do {} while (0)
#endif

/* --- типы из libpayload usb.h (BSD-3-Clause, coreboot) --- */

typedef enum { host_to_device = 0, device_to_host = 1 } dev_req_dir;
typedef enum { standard_type = 0, class_type = 1, vendor_type = 2,
               reserved_type = 3 } dev_req_type;
typedef enum { dev_recp = 0, iface_recp = 1, endp_recp = 2,
               other_recp = 3 } dev_req_recp;

enum { DT_DEV = 1, DT_CFG = 2, DT_STR = 3, DT_INTF = 4, DT_ENDP = 5 };

typedef enum {
    GET_STATUS = 0, CLEAR_FEATURE = 1, SET_FEATURE = 3, SET_ADDRESS = 5,
    GET_DESCRIPTOR = 6, SET_DESCRIPTOR = 7, GET_CONFIGURATION = 8,
    SET_CONFIGURATION = 9, GET_INTERFACE = 10, SET_INTERFACE = 11,
    SYNCH_FRAME = 12
} bRequest_Codes;

typedef enum { ENDPOINT_HALT = 0, DEVICE_REMOTE_WAKEUP = 1,
               TEST_MODE = 2 } feature_selectors;

#define SET_ADDRESS_MDELAY 2
#define USB_MAX_PROCESSING_TIME_US (5 * 1000 * 1000)
#define USB_TIMEOUT -65

typedef struct {
    unsigned char bDescLength;
    unsigned char bDescriptorType;
    unsigned char bNbrPorts;
    union {
        struct {
            unsigned long logicalPowerSwitchingMode:2;
            unsigned long isCompoundDevice:1;
            unsigned long overcurrentProtectionMode:2;
            unsigned long ttThinkTime:2;
            unsigned long arePortIndicatorsSupported:1;
            unsigned long:8;
        } __packed;
        unsigned short wHubCharacteristics;
    } __packed;
    unsigned char bPowerOn2PwrGood;
    unsigned char bHubContrCurrent;
    char DeviceRemovable[];
} __packed hub_descriptor_t;

typedef struct {
    unsigned char bLength;
    unsigned char bDescriptorType;
    unsigned short bcdUSB;
    unsigned char bDeviceClass;
    unsigned char bDeviceSubClass;
    unsigned char bDeviceProtocol;
    unsigned char bMaxPacketSize0;
    unsigned short idVendor;
    unsigned short idProduct;
    unsigned short bcdDevice;
    unsigned char iManufacturer;
    unsigned char iProduct;
    unsigned char iSerialNumber;
    unsigned char bNumConfigurations;
} __packed device_descriptor_t;

typedef struct {
    unsigned char bLength;
    unsigned char bDescriptorType;
    unsigned short wTotalLength;
    unsigned char bNumInterfaces;
    unsigned char bConfigurationValue;
    unsigned char iConfiguration;
    unsigned char bmAttributes;
    unsigned char bMaxPower;
} __packed configuration_descriptor_t;

typedef struct {
    unsigned char bLength;
    unsigned char bDescriptorType;
    unsigned char bInterfaceNumber;
    unsigned char bAlternateSetting;
    unsigned char bNumEndpoints;
    unsigned char bInterfaceClass;
    unsigned char bInterfaceSubClass;
    unsigned char bInterfaceProtocol;
    unsigned char iInterface;
} __packed interface_descriptor_t;

typedef struct {
    unsigned char bLength;
    unsigned char bDescriptorType;
    unsigned char bEndpointAddress;
    unsigned char bmAttributes;
    unsigned short wMaxPacketSize;
    unsigned char bInterval;
} __packed endpoint_descriptor_t;

typedef struct {
    union {
        struct {
            dev_req_recp req_recp:5;
            dev_req_type req_type:2;
            dev_req_dir data_dir:1;
        } __packed;
        unsigned char bmRequestType;
    } __packed;
    unsigned char bRequest;
    unsigned short wValue;
    unsigned short wIndex;
    unsigned short wLength;
} __packed dev_req_t;

struct usbdev_hc;
typedef struct usbdev_hc hci_t;

struct usbdev;
typedef struct usbdev usbdev_t;

typedef enum { SETUP, IN, OUT } direction_t;
typedef enum { CONTROL = 0, ISOCHRONOUS = 1, BULK = 2, INTERRUPT = 3
} endpoint_type;

typedef struct {
    usbdev_t *dev;
    int endpoint;
    direction_t direction;
    int toggle;
    int maxpacketsize;
    endpoint_type type;
    int interval;
} endpoint_t;

typedef enum {
    UNKNOWN_SPEED = -1,
    FULL_SPEED = 0,
    LOW_SPEED = 1,
    HIGH_SPEED = 2,
    SUPER_SPEED = 3,
    SUPER_SPEED_PLUS = 4,
} usb_speed;

struct usbdev {
    hci_t *controller;
    endpoint_t endpoints[32];
    int num_endp;
    int address;
    int hub;
    int port;
    usb_speed speed;
    u32 quirks;
    void *data;
    device_descriptor_t *descriptor;
    configuration_descriptor_t *configuration;
    void (*init) (usbdev_t *dev);
    void (*destroy) (usbdev_t *dev);
    void (*poll) (usbdev_t *dev);
};

typedef enum { OHCI = 0, UHCI = 1, EHCI = 2, XHCI = 3, DWC2 = 4 } hc_type;

struct usbdev_hc {
    hci_t *next;
    uintptr_t reg_base;
    pcidev_t pcidev;
    hc_type type;
    int latest_address;
    usbdev_t *devices[128];

    void (*start) (hci_t *controller);
    void (*stop) (hci_t *controller);
    void (*reset) (hci_t *controller);
    void (*init) (hci_t *controller);
    void (*shutdown) (hci_t *controller);

    int (*bulk) (endpoint_t *ep, int size, u8 *data, int finalize);
    int (*bulk_timeout) (endpoint_t *ep, int size, u8 *data, int timeout_us);
    int (*control) (usbdev_t *dev, direction_t pid, int dr_length,
                    void *devreq, int data_length, u8 *data);
    void* (*create_intr_queue) (endpoint_t *ep, int reqsize, int reqcount, int reqtiming);
    void (*destroy_intr_queue) (endpoint_t *ep, void *queue);
    u8* (*poll_intr_queue) (void *queue);
    void *instance;

    usbdev_t *(*set_address) (hci_t *controller, usb_speed speed,
                              int hubport, int hubaddr);
    int (*finish_device_config) (usbdev_t *dev);
    void (*destroy_device) (hci_t *controller, int devaddr);
};

static inline unsigned char
gen_bmRequestType(dev_req_dir dir, dev_req_type type, dev_req_recp recp)
{
    return (unsigned char)((dir << 7) | (type << 5) | recp);
}

/* --- время: udelay крутит (таймауты ядра libpayload), mdelay спит --- */

static uint64_t ud_now_ns(void);

/* sched_get_time_ns() - тиковое время (гранулярность до 10 мс), для udelay
   нужен TSC: калибруем один раз по тиковому времени. */
static uint64_t g_tsc_per_us;

static void ud_calibrate_tsc(void) {
    if (g_tsc_per_us) return;
    uint64_t t0 = ud_now_ns();
    uint64_t c0 = rdtsc();
    uint64_t guard = 0;
    while (ud_now_ns() - t0 < 20000000ull && ++guard < 800000000ull)
        __asm__ volatile("pause");
    uint64_t dt = ud_now_ns() - t0;
    uint64_t dc = rdtsc() - c0;
    if (dt >= 1000000ull)
        g_tsc_per_us = dc / (dt / 1000ull);
    if (!g_tsc_per_us) g_tsc_per_us = 1000;   /* фолбэк: считать ~1 ГГц */
}

static inline void udelay(unsigned us) {
    if (!g_tsc_per_us) ud_calibrate_tsc();
    uint64_t end = rdtsc() + (uint64_t)us * g_tsc_per_us;
    while ((int64_t)(rdtsc() - end) < 0)
        __asm__ volatile("pause");
}

static uint64_t g_owner_tid;   /* владелец - поток xhci (may_nap) */

static inline void mdelay(unsigned ms) {
    thread_t *cur = sched_get_current();
    if (cur && g_owner_tid && cur->tid == g_owner_tid)
        sched_sleep_ms(ms);
    else
        udelay(ms * 1000u);
}

/* fatal из libpayload: в потоковой ОС не имеем права засыпать навечно -
   только лог, вызывающий код продолжит с ошибкой возврата. */
#define fatal(...) do { \
    kprintf(0, "[xhci] FATAL: "); \
    kprintf(0, __VA_ARGS__); \
} while (0)

/* --- адреса: HHDM <-> физ. (DMA-память всегда ниже 4 ГиБ) --- */

extern void *pmm_alloc_order(int order);
extern void pmm_free_order(void *addr, int order);

static inline uint64_t virt_to_phys(const void *v) {
    return (uint64_t)(uintptr_t)v - pmm_get_hhdmoffset();
}
static inline void *phys_to_virt(uint64_t p) {
    return (void *)(uintptr_t)(p + pmm_get_hhdmoffset());
}

static void *ud_map_mmio_bar(uint64_t phys) {
    return vmm_map_mmio(phys, 0x10000,
        PTE_PRESENT | PTE_WRITABLE | PTE_NX | PTE_CACHE_DISABLE | PTE_WRITE_THROUGH);
}

/* --- DMA-alloc: страницы pmm ниже 4 ГиБ + реестр для free()/coherent --- */

#define UD_DMA_MAX 1024
typedef struct { void *ptr; void *base; int order; size_t size; } ud_dma_rec_t;
static ud_dma_rec_t g_dma_tab[UD_DMA_MAX];
static int g_dma_n;

static void *dma_memalign(size_t align, size_t size) {
    if (size == 0) size = 1;
    size_t total = size + (align > 4096 ? align : 0);
    size_t pages = (total + 4095) / 4096;
    int order = 0;
    while (((size_t)1 << order) < pages) ++order;
    if (order >= 10) return NULL;
    for (int t = 0; t < 16; ++t) {
        void *raw = pmm_alloc_order(order);
        if (!raw) return NULL;
        uintptr_t p = (uintptr_t)raw;
        if (align > 1)
            p = (p + (align - 1)) & ~(uintptr_t)(align - 1);
        uint64_t phys = virt_to_phys((void *)p);
        if (phys >= 0x100000000ull || phys + size >= 0x100000000ull) {
            pmm_free_order(raw, order);
            continue;
        }
        if (g_dma_n >= UD_DMA_MAX) { pmm_free_order(raw, order); return NULL; }
        memset((void *)p, 0, size);
        g_dma_tab[g_dma_n].ptr = (void *)p;
        g_dma_tab[g_dma_n].base = raw;
        g_dma_tab[g_dma_n].order = order;
        g_dma_tab[g_dma_n].size = size;
        ++g_dma_n;
        return (void *)p;
    }
    return NULL;
}

static int dma_coherent(void *p) {
    uintptr_t q = (uintptr_t)p;
    for (int i = 0; i < g_dma_n; ++i) {
        uintptr_t b = (uintptr_t)g_dma_tab[i].ptr;
        if (q >= b && q < b + g_dma_tab[i].size) return 1;
    }
    return 0;
}

/* free() в ядре libpayload: DMA-куски - в реестр, остальное - обычный free.
   В трансформированном тексте вызовы заменены на ud_free(). */
static void ud_free(void *p) {
    if (!p) return;
    for (int i = 0; i < g_dma_n; ++i) {
        if (g_dma_tab[i].ptr == p) {
            pmm_free_order(g_dma_tab[i].base, g_dma_tab[i].order);
            g_dma_tab[i] = g_dma_tab[g_dma_n - 1];
            --g_dma_n;
            return;
        }
    }
    free(p);
}

static void *xzalloc(size_t size) {
    void *p = malloc(size);
    if (p) memset(p, 0, size);
    return p;
}

static int dma_initialized(void) { return 1; }

/* --- шимы generic-слоя usb.c (только используемое ядром xHCI) --- */

static hci_t *new_controller(void) {
    hci_t *c = (hci_t *)malloc(sizeof(*c));
    if (c) memset(c, 0, sizeof(*c));
    return c;
}

static void detach_controller(hci_t *controller) { (void)controller; }

static usbdev_t *init_device_entry(hci_t *controller, int num) {
    if (num < 0 || num >= 128) return NULL;
    if (controller->devices[num]) return controller->devices[num];
    usbdev_t *dev = (usbdev_t *)malloc(sizeof(*dev));
    if (!dev) return NULL;
    memset(dev, 0, sizeof(*dev));
    dev->controller = controller;
    dev->address = num;
    dev->hub = -1;
    dev->port = -1;
    controller->devices[num] = dev;
    return dev;
}

static void usb_detach_device(hci_t *controller, int slot) {
    if (slot < 0 || slot >= 128) return;
    free(controller->devices[slot]);
    controller->devices[slot] = NULL;
}

static int get_descriptor(usbdev_t *dev, int bmRequestType, int type, int index,
                          void *buf, int len) {
    dev_req_t req;
    req.bmRequestType = (unsigned char)bmRequestType;
    req.bRequest = GET_DESCRIPTOR;
    req.wValue = (unsigned short)((type << 8) | index);
    req.wIndex = 0;
    req.wLength = (unsigned short)len;
    return dev->controller->control(dev, IN, (int)sizeof(req), &req, len, (u8 *)buf);
}

static int speed_to_default_mps(usb_speed speed) {
    switch (speed) {
        case LOW_SPEED: return 8;
        case FULL_SPEED: return 8;
        case HIGH_SPEED: return 512;
        case SUPER_SPEED: return 512;
        case SUPER_SPEED_PLUS: return 1024;
        default: return 8;
    }
}

static int usb_decode_mps0(usb_speed speed, u8 raw) {
    if (speed >= SUPER_SPEED)
        return raw <= 15 ? (1 << raw) : 512;
    return raw ? raw : speed_to_default_mps(speed);
}

static int is_usb_speed_ss(usb_speed speed) {
    return speed >= SUPER_SPEED;
}

/* из libpayload usb.c: bInterval дескриптора -> INTVAL контекста xHCI */
static int usb_decode_interval(usb_speed speed, endpoint_type type,
                               unsigned char bInterval) {
    if (!bInterval) return 0;
#define UD_LOG2(a) ((sizeof(unsigned) << 3) - __builtin_clz(a) - 1)
    switch (speed) {
        case LOW_SPEED:
            switch (type) {
                case ISOCHRONOUS: case INTERRUPT: return UD_LOG2(bInterval) + 3;
                default: return 0;
            }
        case FULL_SPEED:
            switch (type) {
                case ISOCHRONOUS: return (bInterval - 1) + 3;
                case INTERRUPT: return UD_LOG2(bInterval) + 3;
                default: return 0;
            }
        case HIGH_SPEED:
            switch (type) {
                case ISOCHRONOUS: case INTERRUPT: return bInterval - 1;
                default: return UD_LOG2(bInterval);
            }
        case SUPER_SPEED:
        case SUPER_SPEED_PLUS:
            switch (type) {
                case ISOCHRONOUS: case INTERRUPT: return bInterval - 1;
                default: return 0;
            }
        default: return 0;
    }
#undef UD_LOG2
}

static uint64_t ud_now_ns(void) { return sched_get_time_ns(); }

void xhci_rh_init(usbdev_t *dev);


/* ===== libpayload xhci_private.h ===== */
#ifndef __XHCI_PRIVATE_H
#define __XHCI_PRIVATE_H

//#define USB_DEBUG

//#define XHCI_DUMPS
#define xhci_debug(fmt, args...) usb_debug("%s: " fmt, __func__, ## args)
#ifdef XHCI_SPEW_DEBUG
# define xhci_spew(fmt, args...) xhci_debug(fmt, ##args)
#else
# define xhci_spew(fmt, args...) do {} while (0)
#endif

#define MASK(startbit, lenbit) (((1<<(lenbit))-1)<<(startbit))

/* Make these high enough to not collide with negative XHCI CCs and generic USB_TIMEOUT */
#define CONTROLLER_ERROR	-66
#define COMMUNICATION_ERROR	-67
#define OUT_OF_MEMORY		-68
#define DRIVER_ERROR		-69

#define CC_SUCCESS			 1
#define CC_TRB_ERROR			 5
#define CC_STALL_ERROR			 6
#define CC_RESOURCE_ERROR		 7
#define CC_BANDWIDTH_ERROR		 8
#define CC_NO_SLOTS_AVAILABLE		 9
#define CC_SHORT_PACKET			13
#define CC_EVENT_RING_FULL_ERROR	21
#define CC_COMMAND_RING_STOPPED		24
#define CC_COMMAND_ABORTED		25
#define CC_STOPPED			26
#define CC_STOPPED_LENGTH_INVALID	27

enum {
	TRB_NORMAL = 1,
	TRB_SETUP_STAGE = 2, TRB_DATA_STAGE = 3, TRB_STATUS_STAGE = 4,
	TRB_LINK = 6, TRB_EVENT_DATA = 7,
	TRB_CMD_ENABLE_SLOT = 9, TRB_CMD_DISABLE_SLOT = 10, TRB_CMD_ADDRESS_DEV = 11,
	TRB_CMD_CONFIGURE_EP = 12, TRB_CMD_EVAL_CTX = 13, TRB_CMD_RESET_EP = 14,
	TRB_CMD_STOP_EP = 15, TRB_CMD_SET_TR_DQ = 16, TRB_CMD_NOOP = 23,
	TRB_EV_TRANSFER = 32, TRB_EV_CMD_CMPL = 33, TRB_EV_PORTSC = 34, TRB_EV_HOST = 37,
};
enum { TRB_TRT_NO_DATA = 0, TRB_TRT_OUT_DATA = 2, TRB_TRT_IN_DATA = 3 };
enum { TRB_DIR_OUT = 0, TRB_DIR_IN = 1 };

#define TRB_PORT_FIELD		ptr_low
#define TRB_PORT_START		24
#define TRB_PORT_LEN		8
#define TRB_TL_FIELD		status		/* TL - Transfer Length */
#define TRB_TL_START		0
#define TRB_TL_LEN		17
#define TRB_EVTL_FIELD		status		/* EVTL - (Event TRB) Transfer Length */
#define TRB_EVTL_START		0
#define TRB_EVTL_LEN		24
#define TRB_TDS_FIELD		status		/* TDS - TD Size */
#define TRB_TDS_START		17
#define TRB_TDS_LEN		5
#define TRB_CC_FIELD		status		/* CC - Completion Code */
#define TRB_CC_START		24
#define TRB_CC_LEN		8
#define TRB_C_FIELD		control		/* C - Cycle Bit */
#define TRB_C_START		0
#define TRB_C_LEN		1
#define TRB_TC_FIELD		control		/* TC - Toggle Cycle */
#define TRB_TC_START		1
#define TRB_TC_LEN		1
#define TRB_ENT_FIELD		control		/* ENT - Evaluate Next TRB */
#define TRB_ENT_START		1
#define TRB_ENT_LEN		1
#define TRB_ISP_FIELD		control		/* ISP - Interrupt-on Short Packet */
#define TRB_ISP_START		2
#define TRB_ISP_LEN		1
#define TRB_CH_FIELD		control		/* CH - Chain Bit */
#define TRB_CH_START		4
#define TRB_CH_LEN		1
#define TRB_IOC_FIELD		control		/* IOC - Interrupt On Completion */
#define TRB_IOC_START		5
#define TRB_IOC_LEN		1
#define TRB_IDT_FIELD		control		/* IDT - Immediate Data */
#define TRB_IDT_START		6
#define TRB_IDT_LEN		1
#define TRB_DC_FIELD		control		/* DC - Deconfigure */
#define TRB_DC_START		9
#define TRB_DC_LEN		1
#define TRB_TT_FIELD		control		/* TT - TRB Type */
#define TRB_TT_START		10
#define TRB_TT_LEN		6
#define TRB_TRT_FIELD		control		/* TRT - Transfer Type */
#define TRB_TRT_START		16
#define TRB_TRT_LEN		2
#define TRB_DIR_FIELD		control		/* DIR - Direction */
#define TRB_DIR_START		16
#define TRB_DIR_LEN		1
#define TRB_EP_FIELD		control		/* EP - Endpoint ID */
#define TRB_EP_START		16
#define TRB_EP_LEN		5
#define TRB_ID_FIELD		control		/* ID - Slot ID */
#define TRB_ID_START		24
#define TRB_ID_LEN		8
#define TRB_MASK(tok)		MASK(TRB_##tok##_START, TRB_##tok##_LEN)
#define TRB_GET(tok, trb)	(((trb)->TRB_##tok##_FIELD & TRB_MASK(tok)) \
				 >> TRB_##tok##_START)
#define TRB_SET(tok, trb, to)	(trb)->TRB_##tok##_FIELD = \
				(((trb)->TRB_##tok##_FIELD & ~TRB_MASK(tok)) | \
				 (((to) << TRB_##tok##_START) & TRB_MASK(tok)))
#define TRB_DUMP(tok, trb)	usb_debug(" "#tok"\t0x%04"PRIx32"\n", TRB_GET(tok, trb))

#define TRB_CYCLE		(1 << 0)
typedef volatile struct trb {
	u32 ptr_low;
	u32 ptr_high;
	u32 status;
	u32 control;
} trb_t;

#define TRB_MAX_TD_SIZE	0x1F			/* bits 21:17 of TD Size in TRB */

#define EVENT_RING_SIZE 64
typedef struct {
	trb_t *ring;
	trb_t *cur;
	trb_t *last;
	u8 ccs;
	u8 adv;
} event_ring_t;

/* Never raise this above 256 to prevent transfer event length overflow! */
#define TRANSFER_RING_SIZE 32
typedef struct {
	trb_t *ring;
	trb_t *cur;
	u8 pcs;
} __packed transfer_ring_t;

#define COMMAND_RING_SIZE 4
typedef transfer_ring_t command_ring_t;

#define SC_ROUTE_FIELD		f1		/* ROUTE - Route String */
#define SC_ROUTE_START		0
#define SC_ROUTE_LEN		20
#define SC_SPEED1_FIELD		f1		/* SPEED - Port speed plus one (compared to usb_speed enum) */
#define SC_SPEED1_START		20
#define SC_SPEED1_LEN		4
#define SC_MTT_FIELD		f1		/* MTT - Multi Transaction Translator */
#define SC_MTT_START		25
#define SC_MTT_LEN		1
#define SC_HUB_FIELD		f1		/* HUB - Is this a hub? */
#define SC_HUB_START		26
#define SC_HUB_LEN		1
#define SC_CTXENT_FIELD		f1		/* CTXENT - Context Entries (number of following ep contexts) */
#define SC_CTXENT_START		27
#define SC_CTXENT_LEN		5
#define SC_RHPORT_FIELD		f2		/* RHPORT - Root Hub Port Number */
#define SC_RHPORT_START		16
#define SC_RHPORT_LEN		8
#define SC_NPORTS_FIELD		f2		/* NPORTS - Number of Ports */
#define SC_NPORTS_START		24
#define SC_NPORTS_LEN		8
#define SC_TTID_FIELD		f3		/* TTID - TT Hub Slot ID */
#define SC_TTID_START		0
#define SC_TTID_LEN		8
#define SC_TTPORT_FIELD		f3		/* TTPORT - TT Port Number */
#define SC_TTPORT_START		8
#define SC_TTPORT_LEN		8
#define SC_TTT_FIELD		f3		/* TTT - TT Think Time */
#define SC_TTT_START		16
#define SC_TTT_LEN		2
#define SC_UADDR_FIELD		f4		/* UADDR - USB Device Address */
#define SC_UADDR_START		0
#define SC_UADDR_LEN		8
#define SC_STATE_FIELD		f4		/* STATE - Slot State */
#define SC_STATE_START		27
#define SC_STATE_LEN		5
#define SC_MASK(tok)		MASK(SC_##tok##_START, SC_##tok##_LEN)
#define SC_GET(tok, sc)		(((sc)->SC_##tok##_FIELD & SC_MASK(tok)) \
				 >> SC_##tok##_START)
#define SC_SET(tok, sc, to)	(sc)->SC_##tok##_FIELD = \
				(((sc)->SC_##tok##_FIELD & ~SC_MASK(tok)) | \
				 (((to) << SC_##tok##_START) & SC_MASK(tok)))
#define SC_DUMP(tok, sc)	usb_debug(" "#tok"\t0x%04"PRIx32"\n", SC_GET(tok, sc))
typedef volatile struct slotctx {
	u32 f1;
	u32 f2;
	u32 f3;
	u32 f4;
	u32 rsvd[4];
} slotctx_t;

#define EC_STATE_FIELD		f1		/* STATE - Endpoint State */
#define EC_STATE_START		0
#define EC_STATE_LEN		3
#define EC_INTVAL_FIELD		f1		/* INTVAL - Interval */
#define EC_INTVAL_START		16
#define EC_INTVAL_LEN		8
#define EC_CERR_FIELD		f2		/* CERR - Error Count */
#define EC_CERR_START		1
#define EC_CERR_LEN		2
#define EC_TYPE_FIELD		f2		/* TYPE - EP Type */
#define EC_TYPE_START		3
#define EC_TYPE_LEN		3
#define EC_MBS_FIELD		f2		/* MBS - Max Burst Size */
#define EC_MBS_START		8
#define EC_MBS_LEN		8
#define EC_MPS_FIELD		f2		/* MPS - Max Packet Size */
#define EC_MPS_START		16
#define EC_MPS_LEN		16
#define EC_DCS_FIELD		tr_dq_low	/* DCS - Dequeue Cycle State */
#define EC_DCS_START		0
#define EC_DCS_LEN		1
#define EC_AVRTRB_FIELD		f5		/* AVRTRB - Average TRB Length */
#define EC_AVRTRB_START		0
#define EC_AVRTRB_LEN		16
#define EC_MXESIT_FIELD		f5		/* MXESIT - Max ESIT Payload */
#define EC_MXESIT_START		16
#define EC_MXESIT_LEN		16
#define EC_BPKTS_FIELD		rsvd[0]		/* BPKTS - packets tx in scheduled uframe */
#define EC_BPKTS_START		0
#define EC_BPKTS_LEN		6
#define EC_BBM_FIELD		rsvd[0]		/* BBM - burst mode for scheduling */
#define EC_BBM_START		11
#define EC_BBM_LEN		1

#define EC_MASK(tok)		MASK(EC_##tok##_START, EC_##tok##_LEN)
#define EC_GET(tok, ec)		(((ec)->EC_##tok##_FIELD & EC_MASK(tok)) \
				 >> EC_##tok##_START)
#define EC_SET(tok, ec, to)	(ec)->EC_##tok##_FIELD = \
				(((ec)->EC_##tok##_FIELD & ~EC_MASK(tok)) | \
				 (((to) << EC_##tok##_START) & EC_MASK(tok)))
#define EC_DUMP(tok, ec)	usb_debug(" "#tok"\t0x%04"PRIx32"\n", EC_GET(tok, ec))
enum { EP_ISOC_OUT = 1, EP_BULK_OUT = 2, EP_INTR_OUT = 3,
	EP_CONTROL = 4, EP_ISOC_IN = 5, EP_BULK_IN = 6, EP_INTR_IN = 7 };
typedef volatile struct epctx {
	u32 f1;
	u32 f2;
	u32 tr_dq_low;
	u32 tr_dq_high;
	u32 f5;
	u32 rsvd[3];
} epctx_t;

#define NUM_EPS 32

typedef union devctx {
	/* set of pointers, so we can dynamically adjust Slot/EP context size */
	struct {
		union {
			slotctx_t *slot;
			void *raw;	/* Pointer to the whole dev context. */
		};
		epctx_t *ep0;
		epctx_t *eps1_30[NUM_EPS - 2];
	};
	epctx_t *ep[NUM_EPS];	/* At index 0 it's actually the slotctx,
					we have it like that so we can use
					the ep_id directly as index. */
} devctx_t;

typedef struct inputctx {
	union {		    /* The drop flags are located at the start of the */
		u32 *drop;  /* structure, so a pointer to them is equivalent */
		void *raw;  /* to a pointer to the whole (raw) input context. */
	};
	u32 *add;
	devctx_t dev;
} inputctx_t;

typedef struct intrq {
	size_t size;	/* Size of each transfer */
	size_t count;	/* The number of TRBs to fill at once */
	trb_t *next;	/* The next TRB expected to be processed by the controller */
	trb_t *ready;	/* The last TRB in the transfer ring processed by the controller */
	endpoint_t *ep;
} intrq_t;

typedef struct devinfo {
	devctx_t ctx;
	transfer_ring_t *transfer_rings[NUM_EPS];
	intrq_t *interrupt_queues[NUM_EPS];
} devinfo_t;

typedef struct erst_entry {
	u32 seg_base_lo;
	u32 seg_base_hi;
	u32 seg_size;
	u32 rsvd;
} erst_entry_t;

#define CAP_CAPLEN_FIELD		hciparams
#define CAP_CAPLEN_START		0
#define CAP_CAPLEN_LEN			8
#define CAP_CAPVER_FIELD		hciparams
#define CAP_CAPVER_START		16
#define CAP_CAPVER_LEN			16
#define CAP_CAPVER_HI_FIELD		hciparams
#define CAP_CAPVER_HI_START		24
#define CAP_CAPVER_HI_LEN		8
#define CAP_CAPVER_LO_FIELD		hciparams
#define CAP_CAPVER_LO_START		16
#define CAP_CAPVER_LO_LEN		8
#define CAP_MAXSLOTS_FIELD		hcsparams1
#define CAP_MAXSLOTS_START		0
#define CAP_MAXSLOTS_LEN		7
#define CAP_MAXINTRS_FIELD		hcsparams1
#define CAP_MAXINTRS_START		7
#define CAP_MAXINTRS_LEN		11
#define CAP_MAXPORTS_FIELD		hcsparams1
#define CAP_MAXPORTS_START		24
#define CAP_MAXPORTS_LEN		8
#define CAP_IST_FIELD			hcsparams2
#define CAP_IST_START			0
#define CAP_IST_LEN			4
#define CAP_ERST_MAX_FIELD		hcsparams2
#define CAP_ERST_MAX_START		4
#define CAP_ERST_MAX_LEN		4
#define CAP_MAX_SCRATCH_BUFS_HI_FIELD	hcsparams2
#define CAP_MAX_SCRATCH_BUFS_HI_START	21
#define CAP_MAX_SCRATCH_BUFS_HI_LEN	5
#define CAP_MAX_SCRATCH_BUFS_LO_FIELD	hcsparams2
#define CAP_MAX_SCRATCH_BUFS_LO_START	27
#define CAP_MAX_SCRATCH_BUFS_LO_LEN	5
#define CAP_U1_LATENCY_FIELD		hcsparams3
#define CAP_U1_LATENCY_START		0
#define CAP_U1_LATENCY_LEN		8
#define CAP_U2_LATENCY_FIELD		hcsparams3
#define CAP_U2_LATENCY_START		16
#define CAP_U2_LATENCY_LEN		16
#define CAP_CSZ_FIELD			hccparams
#define CAP_CSZ_START			2
#define CAP_CSZ_LEN			1

#define CAP_MASK(tok)		MASK(CAP_##tok##_START, CAP_##tok##_LEN)
#define CAP_GET(tok, cap)	((read32(&(cap)->CAP_##tok##_FIELD) & CAP_MASK(tok)) \
				 >> CAP_##tok##_START)

#define CTXSIZE(xhci) (CAP_GET(CSZ, (xhci)->capreg) ? 64 : 32)

typedef struct xhci {
	struct capreg {
		u32 hciparams;
		u32 hcsparams1;
		u32 hcsparams2;
		u32 hcsparams3;
		u32 hccparams;
		u32 dboff;
		u32 rtsoff;
	} __packed * capreg;

	/* opreg is R/W is most places, so volatile access is necessary.
	   volatile means that the compiler seeks byte writes if possible,
	   making bitfields unusable for MMIO register blocks. Yay C :-( */
	volatile struct opreg {
		u32 usbcmd; /* 0x00 */
#define USBCMD_RS (1 << 0)
#define USBCMD_HCRST (1 << 1)
#define USBCMD_INTE (1 << 2)
		u32 usbsts; /* 0x04 */
#define USBSTS_HCH (1 << 0)
#define USBSTS_HSE (1 << 2)
#define USBSTS_EINT (1 << 3)
#define USBSTS_PCD (1 << 4)
#define USBSTS_CNR (1 << 11)
#define USBSTS_PRSRV_MASK ((1 << 1) | 0xffffe000)
		u32 pagesize; /* 0x08 */
		u8 res1[0x13-0x0c+1]; /* 0x0C */
		u32 dnctrl; /* 0x14 */
		u32 crcr_lo; /* 0x18 */
		u32 crcr_hi; /* 0x1C */
#define CRCR_RCS (1 << 0)
#define CRCR_CS (1 << 1)
#define CRCR_CA (1 << 2)
#define CRCR_CRR (1 << 3)
		u8 res2[0x2f-0x20+1]; /* 0x20 */
		u32 dcbaap_lo; /* 0x30 */
		u32 dcbaap_hi; /* 0x34 */
		u32 config; /* 0x38 */
#define CONFIG_LP_MASK_MaxSlotsEn 0xff
		u8 res3[0x3ff-0x3c+1]; /* 0x3C */
		struct {
			u32 portsc; /* 0x400 + 4 * port */
#define PORTSC_CCS (1 << 0)
#define PORTSC_PED (1 << 1)
	// BIT 2 rsvdZ
#define PORTSC_OCA (1 << 3)
#define PORTSC_PR (1 << 4)
#define PORTSC_PLS (1 << 5)
#define PORTSC_PLS_MASK MASK(5, 4)
#define PORTSC_PP (1 << 9)
#define PORTSC_PORT_SPEED_START 10
#define PORTSC_PORT_SPEED (1 << PORTSC_PORT_SPEED_START)
#define PORTSC_PORT_SPEED_MASK MASK(PORTSC_PORT_SPEED_START, 4)
#define PORTSC_PIC (1 << 14)
#define PORTSC_PIC_MASK MASK(14, 2)
#define PORTSC_LWS (1 << 16)
#define PORTSC_CSC (1 << 17)
#define PORTSC_PEC (1 << 18)
#define PORTSC_WRC (1 << 19)
#define PORTSC_OCC (1 << 20)
#define PORTSC_PRC (1 << 21)
#define PORTSC_PLC (1 << 22)
#define PORTSC_CEC (1 << 23)
#define PORTSC_CAS (1 << 24)
#define PORTSC_WCE (1 << 25)
#define PORTSC_WDE (1 << 26)
#define PORTSC_WOE (1 << 27)
	// BIT 29:28 rsvdZ
#define PORTSC_DR (1 << 30)
#define PORTSC_WPR (1 << 31)
#define PORTSC_RW_MASK (PORTSC_PR | PORTSC_PLS_MASK | PORTSC_PP | PORTSC_PIC_MASK | PORTSC_LWS | PORTSC_WCE | PORTSC_WDE | PORTSC_WOE)
			u32 portpmsc; /* 0x404 + 4 * port */
			u32 portli; /* 0x408 + 4 * port */
			u32 res; /* 0x40C + 4 * port */
		} __packed prs[];
	} __packed * opreg;

	/* R/W, volatile, MMIO -> no bitfields */
	volatile struct hcrreg {
		u32 mfindex;
		u8 res1[0x20-0x4];
		struct {
			u32 iman;
			u32 imod;
			u32 erstsz;
			u32 res;
			u32 erstba_lo;
			u32 erstba_hi;
			u32 erdp_lo;
			u32 erdp_hi;
		} __packed intrrs[]; // up to 1024, but maximum host specific, given in capreg->MaxIntrs
	} __packed * hcrreg;

	/* R/W, volatile, MMIO -> no bitfields */
	volatile u32 *dbreg;

	/* R/W, volatile, Memory -> bitfields allowed */
	u64 *dcbaa;	/* pointers to sp_ptrs and output (device) contexts */
	u64 *sp_ptrs;	/* pointers to scratchpad buffers */

	command_ring_t cr;
	event_ring_t er;
	volatile erst_entry_t *ev_ring_table;

	usbdev_t *roothub;

	u8 max_slots_en;
	devinfo_t *dev;	/* array of devinfos by slot_id */

#define DMA_SIZE (64 * 1024)
	void *dma_buffer;
} xhci_t;

#define XHCI_INST(controller) ((xhci_t*)((controller)->instance))

void *xhci_align(const size_t min_align, const size_t size);
void xhci_init_cycle_ring(transfer_ring_t *, const size_t ring_size);
usbdev_t *xhci_set_address(hci_t *, usb_speed speed, int hubport, int hubaddr);
int xhci_finish_device_config(usbdev_t *);
void xhci_destroy_dev(hci_t *, int slot_id);

void xhci_reset_event_ring(event_ring_t *);
void xhci_advance_event_ring(xhci_t *);
void xhci_update_event_dq(xhci_t *);
void xhci_handle_events(xhci_t *);
int xhci_wait_for_command_aborted(xhci_t *, const trb_t *);
int xhci_wait_for_command_done(xhci_t *, const trb_t *, int clear_event);
int xhci_wait_for_transfer(xhci_t *, const int slot_id, const int ep_id,
			   unsigned long timeout_us);

void xhci_clear_trb(trb_t *, int pcs);

trb_t *xhci_next_command_trb(xhci_t *);
void xhci_post_command(xhci_t *);
int xhci_cmd_enable_slot(xhci_t *, int *slot_id);
int xhci_cmd_disable_slot(xhci_t *, int slot_id);
int xhci_cmd_address_device(xhci_t *, int slot_id, inputctx_t *);
int xhci_cmd_configure_endpoint(xhci_t *, int slot_id, int config_id, inputctx_t *);
int xhci_cmd_evaluate_context(xhci_t *, int slot_id, inputctx_t *);
int xhci_cmd_reset_endpoint(xhci_t *, int slot_id, int ep);
int xhci_cmd_stop_endpoint(xhci_t *, int slot_id, int ep);
int xhci_cmd_set_tr_dq(xhci_t *, int slot_id, int ep, trb_t *, int dcs);

static inline int xhci_ep_id(const endpoint_t *const ep) {
	return ((ep->endpoint & 0x7f) * 2) + (ep->direction != OUT);
}

#ifdef XHCI_DUMPS
void xhci_dump_slotctx(const slotctx_t *);
void xhci_dump_epctx(const epctx_t *);
void xhci_dump_devctx(const devctx_t *, const u32 ctx_mask);
void xhci_dump_inputctx(const inputctx_t *);
void xhci_dump_transfer_trb(const trb_t *);
void xhci_dump_transfer_trbs(const trb_t *first, const trb_t *last);
#else
#define xhci_dump_slotctx(args...)		do {} while (0)
#define xhci_dump_epctx(args...)		do {} while (0)
#define xhci_dump_devctx(args...)		do {} while (0)
#define xhci_dump_inputctx(args...)		do {} while (0)
#define xhci_dump_transfer_trb(args...)		do {} while (0)
#define xhci_dump_transfer_trbs(args...)	do {} while (0)
#endif

#endif

/* ===== libpayload xhci.c / xhci_commands.c / xhci_events.c / xhci_devconf.c ===== */
//#define XHCI_SPEW_DEBUG


static void xhci_start(hci_t *controller);
static void xhci_stop(hci_t *controller);
static void xhci_reset(hci_t *controller);
static void xhci_reinit(hci_t *controller);
static void xhci_shutdown(hci_t *controller);
static int xhci_bulk(endpoint_t *ep, int size, u8 *data, int finalize);
static int xhci_bulk_timeout(endpoint_t *ep, int size, u8 *data, int timeout_us);
static int xhci_control(usbdev_t *dev, direction_t dir, int drlen, void *devreq,
			 int dalen, u8 *data);
static void* xhci_create_intr_queue(endpoint_t *ep, int reqsize, int reqcount, int reqtiming);
static void xhci_destroy_intr_queue(endpoint_t *ep, void *queue);
static u8* xhci_poll_intr_queue(void *queue);

/*
 * Some structures must not cross page boundaries. To get this,
 * we align them by their size (or the next greater power of 2).
 */
void *
xhci_align(const size_t min_align, const size_t size)
{
	size_t align;
	if (!(size & (size - 1)))
		align = size; /* It's a power of 2 */
	else
		align = 1 << ((sizeof(unsigned) << 3) - __builtin_clz(size));
	if (align < min_align)
		align = min_align;
	xhci_spew("Aligning %zu to %zu\n", size, align);
	return dma_memalign(align, size);
}

void
xhci_clear_trb(trb_t *const trb, const int pcs)
{
	trb->ptr_low	= 0;
	trb->ptr_high	= 0;
	trb->status	= 0;
	trb->control	= !pcs;
}

void
xhci_init_cycle_ring(transfer_ring_t *const tr, const size_t ring_size)
{
	memset((void *)tr->ring, 0, ring_size * sizeof(*tr->ring));
	TRB_SET(TT, &tr->ring[ring_size - 1], TRB_LINK);
	TRB_SET(TC, &tr->ring[ring_size - 1], 1);
	/* only one segment that points to itself */
	tr->ring[ring_size - 1].ptr_low = virt_to_phys(tr->ring);

	tr->pcs = 1;
	tr->cur = tr->ring;
}

/* On Panther Point: switch ports shared with EHCI to xHCI */


static long
xhci_handshake(volatile u32 *const reg, u32 mask, u32 wait_for, long timeout_us)
{
	if (timeout_us <= 0)
		return 0;
	while ((*reg & mask) != wait_for && timeout_us != 0) {
		--timeout_us;
		udelay(1);
	}
	return timeout_us;
}

static int
xhci_wait_ready(xhci_t *const xhci)
{
	xhci_debug("Waiting for controller to be ready... ");
	if (!xhci_handshake(&xhci->opreg->usbsts, USBSTS_CNR, 0, 100000L)) {
		usb_debug("timeout!\n");
		return -1;
	}
	usb_debug("ok.\n");
	return 0;
}

hci_t *
xhci_init(unsigned long physical_bar)
{
	int i;

	if (!physical_bar)
		goto _exit_xhci;

	/* First, allocate and initialize static controller structures */

	hci_t *const controller = new_controller();
	controller->type		= XHCI;
	controller->start		= xhci_start;
	controller->stop		= xhci_stop;
	controller->reset		= xhci_reset;
	controller->init		= xhci_reinit;
	controller->shutdown		= xhci_shutdown;
	controller->bulk		= xhci_bulk;
	controller->bulk_timeout	= xhci_bulk_timeout;
	controller->control		= xhci_control;
	controller->set_address		= xhci_set_address;
	controller->finish_device_config = xhci_finish_device_config;
	controller->destroy_device	= xhci_destroy_dev;
	controller->create_intr_queue	= xhci_create_intr_queue;
	controller->destroy_intr_queue	= xhci_destroy_intr_queue;
	controller->poll_intr_queue	= xhci_poll_intr_queue;
	controller->pcidev		= 0;

	controller->reg_base = (uintptr_t)physical_bar;
	controller->instance = xzalloc(sizeof(xhci_t));
	xhci_t *const xhci = (xhci_t *)controller->instance;

	init_device_entry(controller, 0);
	xhci->roothub = controller->devices[0];
	xhci->cr.ring = xhci_align(64, COMMAND_RING_SIZE * sizeof(trb_t));
	xhci->er.ring = xhci_align(64, EVENT_RING_SIZE * sizeof(trb_t));
	xhci->ev_ring_table = xhci_align(64, sizeof(erst_entry_t));
	if (!xhci->roothub || !xhci->cr.ring ||
			!xhci->er.ring || !xhci->ev_ring_table) {
		xhci_debug("Out of memory\n");
		goto _free_xhci;
	}

	{
		uintptr_t mmio = (uintptr_t)ud_map_mmio_bar(physical_bar);
		xhci->capreg = (void *)mmio;
		xhci->opreg = (void *)(mmio + CAP_GET(CAPLEN, xhci->capreg));
		xhci->hcrreg = (void *)(mmio + xhci->capreg->rtsoff);
		xhci->dbreg = (void *)(mmio + xhci->capreg->dboff);
	}

	xhci_debug("regbase: 0x%"PRIxPTR"\n", physical_bar);
	xhci_debug("caplen:  0x%"PRIx32"\n", CAP_GET(CAPLEN, xhci->capreg));
	xhci_debug("rtsoff:  0x%"PRIx32"\n", xhci->capreg->rtsoff);
	xhci_debug("dboff:   0x%"PRIx32"\n", xhci->capreg->dboff);

	xhci_debug("hciversion: %"PRIx8".%"PRIx8"\n",
		   CAP_GET(CAPVER_HI, xhci->capreg), CAP_GET(CAPVER_LO, xhci->capreg));
	if ((CAP_GET(CAPVER, xhci->capreg) < 0x96) ||
	    (CAP_GET(CAPVER, xhci->capreg) > 0x120)) {
		xhci_debug("Unsupported xHCI version\n");
		goto _free_xhci;
	}

	xhci_debug("context size: %dB\n", CTXSIZE(xhci));
	xhci_debug("maxslots: 0x%02"PRIx32"\n", CAP_GET(MAXSLOTS, xhci->capreg));
	xhci_debug("maxports: 0x%02"PRIx32"\n", CAP_GET(MAXPORTS, xhci->capreg));
	const unsigned pagesize = xhci->opreg->pagesize << 12;
	xhci_debug("pagesize: 0x%04x\n", pagesize);

	/*
	 * We haven't touched the hardware yet. So we allocate all dynamic
	 * structures at first and can still chicken out easily if we run out
	 * of memory.
	 */
	xhci->max_slots_en = CAP_GET(MAXSLOTS, xhci->capreg) &
		CONFIG_LP_MASK_MaxSlotsEn;
	xhci->dcbaa = xhci_align(64, (xhci->max_slots_en + 1) * sizeof(u64));
	xhci->dev = malloc((xhci->max_slots_en + 1) * sizeof(*xhci->dev));
	if (!xhci->dcbaa || !xhci->dev) {
		xhci_debug("Out of memory\n");
		goto _free_xhci;
	}
	memset(xhci->dcbaa, 0x00, (xhci->max_slots_en + 1) * sizeof(u64));
	memset(xhci->dev, 0x00, (xhci->max_slots_en + 1) * sizeof(*xhci->dev));

	/*
	 * Let dcbaa[0] point to another array of pointers, sp_ptrs.
	 * The pointers therein point to scratchpad buffers (pages).
	 */
	const size_t max_sp_bufs =
		CAP_GET(MAX_SCRATCH_BUFS_HI, xhci->capreg) << 5 |
		CAP_GET(MAX_SCRATCH_BUFS_LO, xhci->capreg);
	xhci_debug("max scratchpad bufs: 0x%zx\n", max_sp_bufs);
	if (max_sp_bufs) {
		const size_t sp_ptrs_size = max_sp_bufs * sizeof(u64);
		xhci->sp_ptrs = xhci_align(64, sp_ptrs_size);
		if (!xhci->sp_ptrs) {
			xhci_debug("Out of memory\n");
			goto _free_xhci_structs;
		}
		memset(xhci->sp_ptrs, 0x00, sp_ptrs_size);
		for (i = 0; i < max_sp_bufs; ++i) {
			/* Could use mmap() here if we had it.
			   Maybe there is another way. */
			void *const page = dma_memalign(pagesize, pagesize);
			if (!page) {
				xhci_debug("Out of memory\n");
				goto _free_xhci_structs;
			}
			xhci->sp_ptrs[i] = virt_to_phys(page);
		}
		xhci->dcbaa[0] = virt_to_phys(xhci->sp_ptrs);
	}

	if (dma_initialized()) {
		xhci->dma_buffer = dma_memalign(64 * 1024, DMA_SIZE);
		if (!xhci->dma_buffer) {
			xhci_debug("Not enough memory for DMA bounce buffer\n");
			goto _free_xhci_structs;
		}
	}

	/* Now start working on the hardware */
	if (xhci_wait_ready(xhci))
		goto _free_xhci_structs;

	/* TODO: Check if BIOS claims ownership (and hand over) */

	xhci_reset(controller);
	xhci_reinit(controller);

	xhci->roothub->controller = controller;
	xhci->roothub->init = xhci_rh_init;
	xhci->roothub->init(xhci->roothub);

	return controller;

_free_xhci_structs:
	ud_free(xhci->dma_buffer);
	if (xhci->sp_ptrs) {
		for (i = 0; i < max_sp_bufs; ++i) {
			if (xhci->sp_ptrs[i])
				ud_free(phys_to_virt(xhci->sp_ptrs[i]));
		}
	}
	ud_free(xhci->sp_ptrs);
	ud_free(xhci->dcbaa);
_free_xhci:
	ud_free((void *)xhci->ev_ring_table);
	ud_free((void *)xhci->er.ring);
	ud_free((void *)xhci->cr.ring);
	ud_free(xhci->roothub);
	ud_free(xhci->dev);
	ud_free(xhci);
/* _free_controller: */
	detach_controller(controller);
	ud_free(controller);
_exit_xhci:
	return NULL;
}


static void
xhci_reset(hci_t *const controller)
{
	xhci_t *const xhci = XHCI_INST(controller);

	xhci_stop(controller);

	xhci->opreg->usbcmd |= USBCMD_HCRST;

	/* Existing Intel xHCI controllers require a delay of 1 ms,
	 * after setting the CMD_RESET bit, and before accessing any
	 * HC registers. This allows the HC to complete the
	 * reset operation and be ready for HC register access.
	 * Without this delay, the subsequent HC register access,
	 * may result in a system hang very rarely.
	 */
	if (1)
		mdelay(1);

	xhci_debug("Resetting controller... ");
	if (!xhci_handshake(&xhci->opreg->usbcmd, USBCMD_HCRST, 0, 1000000L))
		usb_debug("timeout!\n");
	else
		usb_debug("ok.\n");
}

static void
xhci_reinit(hci_t *controller)
{
	xhci_t *const xhci = XHCI_INST(controller);

	if (xhci_wait_ready(xhci))
		return;

	/* Enable all available slots */
	xhci->opreg->config = xhci->max_slots_en;

	/* Set DCBAA */
	xhci->opreg->dcbaap_lo = virt_to_phys(xhci->dcbaa);
	xhci->opreg->dcbaap_hi = 0;

	/* Initialize command ring */
	xhci_init_cycle_ring(&xhci->cr, COMMAND_RING_SIZE);
	xhci_debug("command ring @%p (0x%08"PRIxPTR")\n",
		   xhci->cr.ring, virt_to_phys(xhci->cr.ring));
	xhci->opreg->crcr_lo = virt_to_phys(xhci->cr.ring) | CRCR_RCS;
	xhci->opreg->crcr_hi = 0;

	/* Make sure interrupts are disabled */
	xhci->opreg->usbcmd &= ~USBCMD_INTE;

	/* Initialize event ring */
	xhci_reset_event_ring(&xhci->er);
	xhci_debug("event ring @%p (0x%08"PRIxPTR")\n",
		   xhci->er.ring, virt_to_phys(xhci->er.ring));
	xhci_debug("ERST Max: 0x%"PRIx32" ->  0x%x entries\n",
		   CAP_GET(ERST_MAX, xhci->capreg),
		   1 << CAP_GET(ERST_MAX, xhci->capreg));
	memset((void*)xhci->ev_ring_table, 0x00, sizeof(erst_entry_t));
	xhci->ev_ring_table[0].seg_base_lo = virt_to_phys(xhci->er.ring);
	xhci->ev_ring_table[0].seg_base_hi = 0;
	xhci->ev_ring_table[0].seg_size = EVENT_RING_SIZE;

	/* pass event ring table to hardware */
	wmb();
	/* Initialize primary interrupter */
	xhci->hcrreg->intrrs[0].erstsz = 1;
	xhci_update_event_dq(xhci);
	/* erstba has to be written at last */
	xhci->hcrreg->intrrs[0].erstba_lo = virt_to_phys(xhci->ev_ring_table);
	xhci->hcrreg->intrrs[0].erstba_hi = 0;

	xhci_start(controller);

#ifdef USB_DEBUG
	int i;
	for (i = 0; i < 32; ++i) {
		xhci_debug("NOOP run #%d\n", i);
		trb_t *const cmd = xhci_next_command_trb(xhci);
		TRB_SET(TT, cmd, TRB_CMD_NOOP);

		xhci_post_command(xhci);

		/* Wait for result in event ring */
		int cc = xhci_wait_for_command_done(xhci, cmd, 1);

		xhci_debug("Command ring is %srunning: cc: %d\n",
			   (xhci->opreg->crcr_lo & CRCR_CRR) ? "" : "not ", cc);
		if (cc != CC_SUCCESS)
			xhci_debug("noop command failed.\n");
	}
#endif
}

static void
xhci_shutdown(hci_t *const controller)
{
	int i;

	if (controller == 0)
		return;

	detach_controller(controller);

	xhci_t *const xhci = XHCI_INST(controller);
	xhci_stop(controller);


	if (xhci->sp_ptrs) {
		const size_t max_sp_bufs =
			CAP_GET(MAX_SCRATCH_BUFS_HI, xhci->capreg) << 5 |
			CAP_GET(MAX_SCRATCH_BUFS_LO, xhci->capreg);
		for (i = 0; i < max_sp_bufs; ++i) {
			if (xhci->sp_ptrs[i])
				ud_free(phys_to_virt(xhci->sp_ptrs[i]));
		}
	}
	ud_free(xhci->sp_ptrs);
	ud_free(xhci->dma_buffer);
	ud_free(xhci->dcbaa);
	ud_free(xhci->dev);
	ud_free((void *)xhci->ev_ring_table);
	ud_free((void *)xhci->er.ring);
	ud_free((void *)xhci->cr.ring);
	ud_free(xhci);
	ud_free(controller);
}

static void
xhci_start(hci_t *controller)
{
	xhci_t *const xhci = XHCI_INST(controller);

	xhci->opreg->usbcmd |= USBCMD_RS;
	if (!xhci_handshake(&xhci->opreg->usbsts, USBSTS_HCH, 0, 1000000L))
		xhci_debug("Controller didn't start within 1s\n");
}

static void
xhci_stop(hci_t *controller)
{
	xhci_t *const xhci = XHCI_INST(controller);

	xhci->opreg->usbcmd &= ~USBCMD_RS;
	if (!xhci_handshake(&xhci->opreg->usbsts,
			    USBSTS_HCH, USBSTS_HCH, 1000000L))
		xhci_debug("Controller didn't halt within 1s\n");
}

static int
xhci_reset_endpoint(usbdev_t *const dev, endpoint_t *const ep)
{
	xhci_t *const xhci = XHCI_INST(dev->controller);
	const int slot_id = dev->address;
	const int ep_id = ep ? xhci_ep_id(ep) : 1;
	epctx_t *const epctx = xhci->dev[slot_id].ctx.ep[ep_id];

	xhci_debug("Resetting ID %d EP %d (ep state: %d)\n",
		   slot_id, ep_id, EC_GET(STATE, epctx));

	/* Run Reset Endpoint Command if the EP is in Halted state */
	if (EC_GET(STATE, epctx) == 2) {
		const int cc = xhci_cmd_reset_endpoint(xhci, slot_id, ep_id);
		if (cc != CC_SUCCESS) {
			xhci_debug("Reset Endpoint Command failed: %d\n", cc);
			return 1;
		}
	}

	/* Clear TT buffer for bulk and control endpoints behind a TT */
	const int hub = dev->hub;
	if (hub && dev->speed < HIGH_SPEED &&
			dev->controller->devices[hub]->speed == HIGH_SPEED)
		/* TODO */;

	/* Reset transfer ring if the endpoint is in the right state */
	const unsigned ep_state = EC_GET(STATE, epctx);
	if (ep_state == 3 || ep_state == 4) {
		transfer_ring_t *const tr =
				xhci->dev[slot_id].transfer_rings[ep_id];
		const int cc = xhci_cmd_set_tr_dq(xhci, slot_id, ep_id,
						  tr->ring, 1);
		if (cc != CC_SUCCESS) {
			xhci_debug("Set TR Dequeue Command failed: %d\n", cc);
			return 1;
		}
		xhci_init_cycle_ring(tr, TRANSFER_RING_SIZE);
	}

	xhci_debug("Finished resetting ID %d EP %d (ep state: %d)\n",
		   slot_id, ep_id, EC_GET(STATE, epctx));

	return 0;
}

static void
xhci_enqueue_trb(transfer_ring_t *const tr)
{
	const int chain = TRB_GET(CH, tr->cur);
	TRB_SET(C, tr->cur, tr->pcs);
	++tr->cur;

	while (TRB_GET(TT, tr->cur) == TRB_LINK) {
		xhci_spew("Handling LINK pointer\n");
		const int tc = TRB_GET(TC, tr->cur);
		TRB_SET(CH, tr->cur, chain);
		wmb();
		TRB_SET(C, tr->cur, tr->pcs);
		tr->cur = phys_to_virt(tr->cur->ptr_low);
		if (tc)
			tr->pcs ^= 1;
	}
}

static void
xhci_ring_doorbell(endpoint_t *const ep)
{
	/* Ensure all TRB changes are written to memory. */
	wmb();
	XHCI_INST(ep->dev->controller)->dbreg[ep->dev->address] =
		xhci_ep_id(ep);
}

static void
xhci_enqueue_td(transfer_ring_t *const tr, const int ep, const size_t mps,
		const int dalen, void *const data, const int dir)
{
	trb_t *trb = NULL;				/* cur TRB */
	u8 *cur_start = data;				/* cur data pointer */
	size_t length = dalen;				/* remaining bytes */
	size_t packets = (length + mps - 1) / mps;	/* remaining packets */
	size_t residue = 0;				/* residue from last TRB */
	size_t trb_count = 0;				/* TRBs added so far */

	while (length || !trb_count /* enqueue at least one */) {
		const size_t cur_end = ((size_t)cur_start + 0x10000) & ~0xffff;
		size_t cur_length = cur_end - (size_t)cur_start;
		if (length < cur_length) {
			cur_length = length;
			packets = 0;
			length = 0;
		} else if (!0) {
			packets -= (residue + cur_length) / mps;
			residue = (residue + cur_length) % mps;
			length -= cur_length;
		}

		trb = tr->cur;
		xhci_clear_trb(trb, tr->pcs);
		trb->ptr_low = virt_to_phys(cur_start);
		TRB_SET(TL, trb, cur_length);
		TRB_SET(TDS, trb, MIN(TRB_MAX_TD_SIZE, packets));
		TRB_SET(CH, trb, 1);

		if (length && 0) {
			/*
			 * For MTK's xHCI controller, TDS defines a number of
			 * packets that remain to be transferred for a TD after
			 * processing all Max packets in all previous TRBs, that
			 * means don't include the current TRB's.
			 */
			packets -= (residue + cur_length) / mps;
			residue = (residue + cur_length) % mps;
			length -= cur_length;
		}

		/* Check for first, data stage TRB */
		if (!trb_count && ep == 1) {
			TRB_SET(DIR, trb, dir);
			TRB_SET(TT, trb, TRB_DATA_STAGE);
		} else {
			TRB_SET(TT, trb, TRB_NORMAL);
		}
		/*
		 * This is a workaround for Synopsys DWC3. If the ENT flag is
		 * not set for the Normal and Data Stage TRBs. We get Event TRB
		 * with length 0x20d from the controller when we enqueue a TRB
		 * for the IN endpoint with length 0x200.
		 */
		if (!length)
			TRB_SET(ENT, trb, 1);

		xhci_enqueue_trb(tr);

		cur_start += cur_length;
		++trb_count;
	}

	trb = tr->cur;
	xhci_clear_trb(trb, tr->pcs);
	trb->ptr_low = virt_to_phys(trb);	/* for easier debugging only */
	TRB_SET(TT, trb, TRB_EVENT_DATA);
	TRB_SET(IOC, trb, 1);

	xhci_enqueue_trb(tr);
}

static int
xhci_control(usbdev_t *const dev, const direction_t dir,
	     const int drlen, void *const devreq,
	     const int dalen, unsigned char *const src)
{
	unsigned char *data = src;
	xhci_t *const xhci = XHCI_INST(dev->controller);
	epctx_t *const epctx = xhci->dev[dev->address].ctx.ep0;
	transfer_ring_t *const tr = xhci->dev[dev->address].transfer_rings[1];

	const size_t off = (size_t)data & 0xffff;
	if ((off + dalen) > ((TRANSFER_RING_SIZE - 4) << 16)) {
		xhci_debug("Unsupported transfer size\n");
		return -1;
	}

	/* Reset endpoint if it's not running */
	const unsigned ep_state = EC_GET(STATE, epctx);
	if (ep_state > 1) {
		if (xhci_reset_endpoint(dev, NULL))
			return -1;
	}

	if (dalen && !dma_coherent(src)) {
		data = xhci->dma_buffer;
		if (dalen > DMA_SIZE) {
			xhci_debug("Control transfer too large: %d\n", dalen);
			return -1;
		}
		if (dir == OUT)
			memcpy(data, src, dalen);
	}

	/* Fill and enqueue setup TRB */
	trb_t *const setup = tr->cur;
	xhci_clear_trb(setup, tr->pcs);
	setup->ptr_low = ((u32 *)devreq)[0];
	setup->ptr_high = ((u32 *)devreq)[1];
	TRB_SET(TL, setup, 8);
	TRB_SET(TRT, setup, (dalen)
			? ((dir == OUT) ? TRB_TRT_OUT_DATA : TRB_TRT_IN_DATA)
			: TRB_TRT_NO_DATA);
	TRB_SET(TT, setup, TRB_SETUP_STAGE);
	TRB_SET(IDT, setup, 1);
	TRB_SET(IOC, setup, 1);
	xhci_enqueue_trb(tr);

	/* Fill and enqueue data TRBs (if any) */
	if (dalen) {
		const unsigned mps = EC_GET(MPS, epctx);
		const unsigned dt_dir = (dir == OUT) ? TRB_DIR_OUT : TRB_DIR_IN;
		xhci_enqueue_td(tr, 1, mps, dalen, data, dt_dir);
	}

	/* Fill status TRB */
	trb_t *const status = tr->cur;
	xhci_clear_trb(status, tr->pcs);
	TRB_SET(DIR, status, (dir == OUT) ? TRB_DIR_IN : TRB_DIR_OUT);
	TRB_SET(TT, status, TRB_STATUS_STAGE);
	TRB_SET(IOC, status, 1);
	xhci_enqueue_trb(tr);

	/* Ring doorbell for EP0 */
	xhci_ring_doorbell(&dev->endpoints[0]);

	/* Wait for transfer events */
	int i, transferred = 0;
	const int n_stages = 2 + !!dalen;
	for (i = 0; i < n_stages; ++i) {
		const int ret = xhci_wait_for_transfer(xhci, dev->address, 1,
						       USB_MAX_PROCESSING_TIME_US);
		transferred += ret;
		if (ret < 0) {
			if (ret == USB_TIMEOUT) {
				xhci_debug("Stopping ID %d EP 1\n",
					   dev->address);
				xhci_cmd_stop_endpoint(xhci, dev->address, 1);
			}
			xhci_debug("Stage %d/%d failed: %d\n"
				   "  trb ring:   @%p\n"
				   "  setup trb:  @%p\n"
				   "  status trb: @%p\n"
				   "  ep state:   %d -> %d\n"
				   "  usbsts:     0x%08"PRIx32"\n",
				   i, n_stages, ret,
				   tr->ring, setup, status,
				   ep_state, EC_GET(STATE, epctx),
				   xhci->opreg->usbsts);
			return ret;
		}
	}

	if (dir == IN && data != src)
		memcpy(src, data, (transferred < dalen) ? transferred : dalen);
	return transferred;
}

static int
xhci_bulk_timeout(endpoint_t *const ep, const int size, u8 *const src,
		  int timeout_us)
{
	u8 *data = src;
	xhci_t *const xhci = XHCI_INST(ep->dev->controller);
	const int slot_id = ep->dev->address;
	const int ep_id = xhci_ep_id(ep);
	epctx_t *const epctx = xhci->dev[slot_id].ctx.ep[ep_id];
	transfer_ring_t *const tr = xhci->dev[slot_id].transfer_rings[ep_id];

	const size_t off = (size_t)data & 0xffff;
	if ((off + size) > ((TRANSFER_RING_SIZE - 2) << 16)) {
		xhci_debug("Unsupported transfer size\n");
		return -1;
	}

	if (!dma_coherent(src)) {
		data = xhci->dma_buffer;
		if (size > DMA_SIZE) {
			xhci_debug("Bulk transfer too large: %d\n", size);
			return -1;
		}
		if (ep->direction == OUT)
			memcpy(data, src, size);
	}

	/* Reset endpoint if it's not running */
	const unsigned ep_state = EC_GET(STATE, epctx);
	if (ep_state > 1) {
		if (xhci_reset_endpoint(ep->dev, ep))
			return -1;
	}

	/* Enqueue transfer and ring doorbell */
	const unsigned mps = EC_GET(MPS, epctx);
	const unsigned dir = (ep->direction == OUT) ? TRB_DIR_OUT : TRB_DIR_IN;
	xhci_enqueue_td(tr, ep_id, mps, size, data, dir);
	xhci_ring_doorbell(ep);

	/* Wait for transfer event */
	const int ret = xhci_wait_for_transfer(xhci, ep->dev->address, ep_id, timeout_us);
	if (ret < 0) {
		if (ret == USB_TIMEOUT) {
			xhci_debug("Stopping ID %d EP %d\n",
				   ep->dev->address, ep_id);
			xhci_cmd_stop_endpoint(xhci, ep->dev->address, ep_id);
		}
		xhci_debug("Bulk transfer failed: %d\n"
			   "  ep state: %d -> %d\n"
			   "  usbsts:   0x%08"PRIx32"\n",
			   ret, ep_state,
			   EC_GET(STATE, epctx),
			   xhci->opreg->usbsts);
		return ret;
	}

	if (ep->direction == IN && data != src)
		memcpy(src, data, (ret < size) ? ret : size);
	return ret;
}

static int xhci_bulk(endpoint_t *ep, int size, u8 *data, int finalize)
{
	return xhci_bulk_timeout(ep, size, data, USB_MAX_PROCESSING_TIME_US);
}

static trb_t *
xhci_next_trb(trb_t *cur, int *const pcs)
{
	++cur;
	while (TRB_GET(TT, cur) == TRB_LINK) {
		if (pcs && TRB_GET(TC, cur))
			*pcs ^= 1;
		cur = phys_to_virt(cur->ptr_low);
	}
	return cur;
}

/* create and hook-up an intr queue into device schedule */
static void *
xhci_create_intr_queue(endpoint_t *const ep,
		       const int reqsize, const int reqcount,
		       const int reqtiming)
{
	/* reqtiming: We ignore it and use the interval from the
		      endpoint descriptor configured earlier. */

	xhci_t *const xhci = XHCI_INST(ep->dev->controller);
	const int slot_id = ep->dev->address;
	const int ep_id = xhci_ep_id(ep);
	transfer_ring_t *const tr = xhci->dev[slot_id].transfer_rings[ep_id];

	if (reqcount > (TRANSFER_RING_SIZE - 2)) {
		xhci_debug("reqcount is too high, at most %d supported\n",
			   TRANSFER_RING_SIZE - 2);
		return NULL;
	}
	if (reqsize > 0x10000) {
		xhci_debug("reqsize is too large, at most 64KiB supported\n");
		return NULL;
	}
	if (xhci->dev[slot_id].interrupt_queues[ep_id]) {
		xhci_debug("Only one interrupt queue per endpoint supported\n");
		return NULL;
	}

	/* Allocate intrq structure and reqdata chunks */

	intrq_t *const intrq = malloc(sizeof(*intrq));
	if (!intrq) {
		xhci_debug("Out of memory\n");
		return NULL;
	}

	int i;
	int pcs = tr->pcs;
	trb_t *cur = tr->cur;
	for (i = 0; i < reqcount; ++i) {
		if (TRB_GET(C, cur) == pcs) {
			xhci_debug("Not enough empty TRBs\n");
			goto _free_return;
		}
		void *const reqdata = xhci_align(1, reqsize);
		if (!reqdata) {
			xhci_debug("Out of memory\n");
			goto _free_return;
		}
		xhci_clear_trb(cur, pcs);
		cur->ptr_low = virt_to_phys(reqdata);
		cur->ptr_high = 0;
		TRB_SET(TL,	cur, reqsize);
		TRB_SET(TT,	cur, TRB_NORMAL);
		TRB_SET(ISP,	cur, 1);
		TRB_SET(IOC,	cur, 1);

		cur = xhci_next_trb(cur, &pcs);
	}

	intrq->size	= reqsize;
	intrq->count	= reqcount;
	intrq->next	= tr->cur;
	intrq->ready	= NULL;
	intrq->ep	= ep;
	xhci->dev[slot_id].interrupt_queues[ep_id] = intrq;

	/* Now enqueue all the prepared TRBs but the last
	   and ring the doorbell. */
	for (i = 0; i < (reqcount - 1); ++i)
		xhci_enqueue_trb(tr);
	xhci_ring_doorbell(ep);

	return intrq;

_free_return:
	cur = tr->cur;
	for (--i; i >= 0; --i) {
		ud_free(phys_to_virt(cur->ptr_low));
		cur = xhci_next_trb(cur, NULL);
	}
	ud_free(intrq);
	return NULL;
}

/* remove queue from device schedule, dropping all data that came in */
static void
xhci_destroy_intr_queue(endpoint_t *const ep, void *const q)
{
	xhci_t *const xhci = XHCI_INST(ep->dev->controller);
	const int slot_id = ep->dev->address;
	const int ep_id = xhci_ep_id(ep);
	transfer_ring_t *const tr = xhci->dev[slot_id].transfer_rings[ep_id];

	intrq_t *const intrq = (intrq_t *)q;

	/* Make sure the endpoint is stopped */
	if (EC_GET(STATE, xhci->dev[slot_id].ctx.ep[ep_id]) == 1) {
		const int cc = xhci_cmd_stop_endpoint(xhci, slot_id, ep_id);
		if (cc != CC_SUCCESS)
			xhci_debug("Warning: Failed to stop endpoint\n");
	}

	/* Process all remaining transfer events */
	xhci_handle_events(xhci);

	/* Free all pending transfers and the interrupt queue structure */
	int i;
	for (i = 0; i < intrq->count; ++i) {
		ud_free(phys_to_virt(intrq->next->ptr_low));
		intrq->next = xhci_next_trb(intrq->next, NULL);
	}
	xhci->dev[slot_id].interrupt_queues[ep_id] = NULL;
	ud_free((void *)intrq);

	/* Reset the controller's dequeue pointer and reinitialize the ring */
	xhci_cmd_set_tr_dq(xhci, slot_id, ep_id, tr->ring, 1);
	xhci_init_cycle_ring(tr, TRANSFER_RING_SIZE);
}

/* read one intr-packet from queue, if available. extend the queue for new input.
   return NULL if nothing new available.
   Recommended use: while (data=poll_intr_queue(q)) process(data);
 */
static u8 *
xhci_poll_intr_queue(void *const q)
{
	if (!q)
		return NULL;

	intrq_t *const intrq = (intrq_t *)q;
	endpoint_t *const ep = intrq->ep;
	xhci_t *const xhci = XHCI_INST(ep->dev->controller);

	/* TODO: Reset interrupt queue if it gets halted? */

	xhci_handle_events(xhci);

	u8 *reqdata = NULL;
	while (!reqdata && intrq->ready) {
		const int ep_id = xhci_ep_id(ep);
		transfer_ring_t *const tr =
			xhci->dev[ep->dev->address].transfer_rings[ep_id];

		/* Fetch the request's buffer */
		reqdata = phys_to_virt(intrq->next->ptr_low);

		/* Enqueue the last (spare) TRB and ring doorbell */
		xhci_enqueue_trb(tr);
		xhci_ring_doorbell(ep);

		/* Reuse the current buffer for the next spare TRB */
		xhci_clear_trb(tr->cur, tr->pcs);
		tr->cur->ptr_low = virt_to_phys(reqdata);
		tr->cur->ptr_high = 0;
		TRB_SET(TL,	tr->cur, intrq->size);
		TRB_SET(TT,	tr->cur, TRB_NORMAL);
		TRB_SET(ISP,	tr->cur, 1);
		TRB_SET(IOC,	tr->cur, 1);

		/* Check if anything was transferred */
		const size_t read = TRB_GET(TL, intrq->next);
		if (!read)
			reqdata = NULL;
		else if (read < intrq->size)
			/* At least zero it, poll interface is rather limited */
			memset(reqdata + read, 0x00, intrq->size - read);

		/* Advance the interrupt queue */
		if (intrq->ready == intrq->next)
			/* This was last TRB being ready */
			intrq->ready = NULL;
		intrq->next = xhci_next_trb(intrq->next, NULL);
	}

	return reqdata;
}

trb_t *
xhci_next_command_trb(xhci_t *const xhci)
{
	xhci_clear_trb(xhci->cr.cur, xhci->cr.pcs);
	return xhci->cr.cur;
}

void
xhci_post_command(xhci_t *const xhci)
{
	xhci_debug("Command %d (@%p)\n",
		   TRB_GET(TT, xhci->cr.cur), xhci->cr.cur);

	TRB_SET(C, xhci->cr.cur, xhci->cr.pcs);
	++xhci->cr.cur;

	/* pass command trb to hardware */
	wmb();
	/* Ring the doorbell */
	xhci->dbreg[0] = 0;

	while (TRB_GET(TT, xhci->cr.cur) == TRB_LINK) {
		xhci_debug("Handling LINK pointer (@%p)\n", xhci->cr.cur);
		const int tc = TRB_GET(TC, xhci->cr.cur);
		TRB_SET(C, xhci->cr.cur, xhci->cr.pcs);
		xhci->cr.cur = phys_to_virt(xhci->cr.cur->ptr_low);
		if (tc)
			xhci->cr.pcs ^= 1;
	}
}

static int
xhci_wait_for_command(xhci_t *const xhci,
		      const trb_t *const cmd_trb,
		      const int clear_event)
{
	int cc;

	cc = xhci_wait_for_command_done(xhci, cmd_trb, clear_event);
	if (cc != USB_TIMEOUT)
		return cc;

	/* Abort command on timeout */
	xhci_debug("Aborting command (@%p), CRCR: 0x%"PRIx32"\n",
		   cmd_trb, xhci->opreg->crcr_lo);
	/*
	 * Ref. xHCI Specification Revision 1.2, May 2019.
	 * Section 5.4.5, Table 5-24.
	 *
	 * Abort the command and stop the ring.
	 */
	xhci->opreg->crcr_lo |= CRCR_CA;
	xhci->opreg->crcr_hi = 0;
	cc = xhci_wait_for_command_aborted(xhci, cmd_trb);

	if (xhci->opreg->crcr_lo & CRCR_CRR)
		fatal("xhci_wait_for_command: Command ring still running\n");

	return cc;
}

/*
 * xhci_cmd_* return >= 0: xhci completion code (cc)
 *		      < 0: driver error code
 */

int
xhci_cmd_enable_slot(xhci_t *const xhci, int *const slot_id)
{
	trb_t *const cmd = xhci_next_command_trb(xhci);
	TRB_SET(TT, cmd, TRB_CMD_ENABLE_SLOT);
	xhci_post_command(xhci);

	int cc = xhci_wait_for_command(xhci, cmd, 0);
	if (cc >= 0) {
		if (cc == CC_SUCCESS) {
			*slot_id = TRB_GET(ID, xhci->er.cur);
			if (*slot_id > xhci->max_slots_en)
				cc = CONTROLLER_ERROR;
		}
		xhci_advance_event_ring(xhci);
		xhci_handle_events(xhci);
	}
	return cc;
}

int
xhci_cmd_disable_slot(xhci_t *const xhci, const int slot_id)
{
	trb_t *const cmd = xhci_next_command_trb(xhci);
	TRB_SET(TT, cmd, TRB_CMD_DISABLE_SLOT);
	TRB_SET(ID, cmd, slot_id);
	xhci_post_command(xhci);

	return xhci_wait_for_command(xhci, cmd, 1);
}

int
xhci_cmd_address_device(xhci_t *const xhci,
			const int slot_id,
			inputctx_t *const ic)
{
	trb_t *const cmd = xhci_next_command_trb(xhci);
	TRB_SET(TT, cmd, TRB_CMD_ADDRESS_DEV);
	TRB_SET(ID, cmd, slot_id);
	cmd->ptr_low = virt_to_phys(ic->raw);
	xhci_post_command(xhci);

	return xhci_wait_for_command(xhci, cmd, 1);
}

int
xhci_cmd_configure_endpoint(xhci_t *const xhci,
			    const int slot_id,
			    const int config_id,
			    inputctx_t *const ic)
{
	trb_t *const cmd = xhci_next_command_trb(xhci);
	TRB_SET(TT, cmd, TRB_CMD_CONFIGURE_EP);
	TRB_SET(ID, cmd, slot_id);
	cmd->ptr_low = virt_to_phys(ic->raw);
	if (config_id == 0)
		TRB_SET(DC, cmd, 1);
	xhci_post_command(xhci);

	return xhci_wait_for_command(xhci, cmd, 1);
}

int
xhci_cmd_evaluate_context(xhci_t *const xhci,
			  const int slot_id,
			  inputctx_t *const ic)
{
	trb_t *const cmd = xhci_next_command_trb(xhci);
	TRB_SET(TT, cmd, TRB_CMD_EVAL_CTX);
	TRB_SET(ID, cmd, slot_id);
	cmd->ptr_low = virt_to_phys(ic->raw);
	xhci_post_command(xhci);

	return xhci_wait_for_command(xhci, cmd, 1);
}

int
xhci_cmd_reset_endpoint(xhci_t *const xhci, const int slot_id, const int ep)
{
	trb_t *const cmd = xhci_next_command_trb(xhci);
	TRB_SET(TT, cmd, TRB_CMD_RESET_EP);
	TRB_SET(ID, cmd, slot_id);
	TRB_SET(EP, cmd, ep);
	xhci_post_command(xhci);

	return xhci_wait_for_command(xhci, cmd, 1);
}

int
xhci_cmd_stop_endpoint(xhci_t *const xhci, const int slot_id, const int ep)
{
	trb_t *const cmd = xhci_next_command_trb(xhci);
	TRB_SET(TT, cmd, TRB_CMD_STOP_EP);
	TRB_SET(ID, cmd, slot_id);
	TRB_SET(EP, cmd, ep);
	xhci_post_command(xhci);

	return xhci_wait_for_command(xhci, cmd, 1);
}

int
xhci_cmd_set_tr_dq(xhci_t *const xhci, const int slot_id, const int ep,
		   trb_t *const dq_trb, const int dcs)
{
	trb_t *const cmd = xhci_next_command_trb(xhci);
	TRB_SET(TT, cmd, TRB_CMD_SET_TR_DQ);
	TRB_SET(ID, cmd, slot_id);
	TRB_SET(EP, cmd, ep);
	cmd->ptr_low = virt_to_phys(dq_trb) | dcs;
	xhci_post_command(xhci);

	return xhci_wait_for_command(xhci, cmd, 1);
}

//#define XHCI_SPEW_DEBUG


void
xhci_reset_event_ring(event_ring_t *const er)
{
	int i;
	for (i = 0; i < EVENT_RING_SIZE; ++i)
		er->ring[i].control &= ~TRB_CYCLE;
	er->cur		= er->ring;
	er->last	= er->ring + EVENT_RING_SIZE;
	er->ccs		= 1;
	er->adv		= 1;
}

static inline int
xhci_event_ready(const event_ring_t *const er)
{
	return (er->cur->control & TRB_CYCLE) == er->ccs;
}

void
xhci_update_event_dq(xhci_t *const xhci)
{
	if (xhci->er.adv) {
		xhci_spew("Updating dq ptr: @%p(0x%08"PRIx32") -> %p\n",
			  phys_to_virt(xhci->hcrreg->intrrs[0].erdp_lo),
			  xhci->hcrreg->intrrs[0].erdp_lo, xhci->er.cur);
		xhci->hcrreg->intrrs[0].erdp_lo = virt_to_phys(xhci->er.cur);
		xhci->hcrreg->intrrs[0].erdp_hi = 0;
		xhci->er.adv = 0;
	}
}

void
xhci_advance_event_ring(xhci_t *const xhci)
{
	xhci->er.cur++;
	xhci->er.adv = 1;
	if (xhci->er.cur == xhci->er.last) {
		xhci_spew("Roll over in event ring\n");
		xhci->er.cur = xhci->er.ring;
		xhci->er.ccs ^= 1;
		xhci_update_event_dq(xhci);
	}
}

static void
xhci_handle_transfer_event(xhci_t *const xhci)
{
	const trb_t *const ev = xhci->er.cur;

	const int cc = TRB_GET(CC, ev);
	const int id = TRB_GET(ID, ev);
	const int ep = TRB_GET(EP, ev);

	intrq_t *intrq;

	if (id && id <= xhci->max_slots_en &&
			(intrq = xhci->dev[id].interrupt_queues[ep])) {
		/* It's a running interrupt endpoint */
		intrq->ready = phys_to_virt(ev->ptr_low);
		if (cc == CC_SUCCESS || cc == CC_SHORT_PACKET) {
			TRB_SET(TL, intrq->ready,
				intrq->size - TRB_GET(EVTL, ev));
		} else {
			xhci_debug("Interrupt Transfer failed: %d\n",
				   cc);
			TRB_SET(TL, intrq->ready, 0);
		}
	} else if (cc == CC_STOPPED || cc == CC_STOPPED_LENGTH_INVALID) {
		/* Ignore 'Forced Stop Events' */
	} else {
		xhci_debug("Warning: "
			   "Spurious transfer event for ID %d, EP %d:\n"
			   "  Pointer: 0x%08x%08x\n"
			   "       TL: 0x%06x\n"
			   "       CC: %d\n",
			   id, ep,
			   ev->ptr_high, ev->ptr_low,
			   TRB_GET(EVTL, ev), cc);
	}
	xhci_advance_event_ring(xhci);
}

static void
xhci_handle_command_completion_event(xhci_t *const xhci)
{
	const trb_t *const ev = xhci->er.cur;

	xhci_debug("Warning: Spurious command completion event:\n"
		   "  Pointer: 0x%08x%08x\n"
		   "       CC: %d\n"
		   "  Slot ID: %d\n"
		   "    Cycle: %d\n",
		   ev->ptr_high, ev->ptr_low,
		   TRB_GET(CC, ev), TRB_GET(ID, ev), ev->control & TRB_CYCLE);
	xhci_advance_event_ring(xhci);
}

static void
xhci_handle_host_controller_event(xhci_t *const xhci)
{
	const trb_t *const ev = xhci->er.cur;

	const int cc = TRB_GET(CC, ev);
	switch (cc) {
	case CC_EVENT_RING_FULL_ERROR:
		xhci_debug("Event ring full! (@%p)\n", xhci->er.cur);
		/*
		 * If we get here, we have processed the whole queue:
		 * xHC pushes this event, when it sees the ring full,
		 * full of other events.
		 * IMO it's save and necessary to update the dequeue
		 * pointer here.
		 */
		xhci_advance_event_ring(xhci);
		xhci_update_event_dq(xhci);
		break;
	default:
		xhci_debug("Warning: Spurious host controller event: %d\n", cc);
		xhci_advance_event_ring(xhci);
		break;
	}
}

/* handle standard types:
 * - command completion event
 * - port status change event
 * - transfer event
 * - host controller event
 */
static void
xhci_handle_event(xhci_t *const xhci)
{
	const trb_t *const ev = xhci->er.cur;

	const int trb_type = TRB_GET(TT, ev);
	switch (trb_type) {
		/* Either pass along the event or advance event ring */
	case TRB_EV_TRANSFER:
		xhci_handle_transfer_event(xhci);
		break;
	case TRB_EV_CMD_CMPL:
		xhci_handle_command_completion_event(xhci);
		break;
	case TRB_EV_PORTSC:
		xhci_debug("Port Status Change Event for %d: %d\n",
			   TRB_GET(PORT, ev), TRB_GET(CC, ev));
		/* We ignore the event as we look for the PORTSC
		   registers instead, at a time when it suits _us_. */
		xhci_advance_event_ring(xhci);
		break;
	case TRB_EV_HOST:
		xhci_handle_host_controller_event(xhci);
		break;
	default:
		xhci_debug("Warning: Spurious event: %d, Completion Code: %d\n",
			   trb_type, TRB_GET(CC, ev));
		xhci_advance_event_ring(xhci);
		break;
	}
}

void
xhci_handle_events(xhci_t *const xhci)
{
	while (xhci_event_ready(&xhci->er))
		xhci_handle_event(xhci);
	xhci_update_event_dq(xhci);
}

static unsigned long
xhci_wait_for_event(const event_ring_t *const er,
		    unsigned long *const timeout_us)
{
	while (!xhci_event_ready(er) && *timeout_us) {
		--*timeout_us;
		udelay(1);
	}
	return *timeout_us;
}

static unsigned long
xhci_wait_for_event_type(xhci_t *const xhci,
		    const int trb_type,
		    unsigned long *const timeout_us)
{
	while (xhci_wait_for_event(&xhci->er, timeout_us)) {
		if (TRB_GET(TT, xhci->er.cur) == trb_type)
			break;

		xhci_handle_event(xhci);
	}
	return *timeout_us;
}

/*
 * Ref. xHCI Specification Revision 1.2, May 2019.
 * Section 4.6.1.2.
 *
 * Process events from xHCI Abort command.
 *
 * Returns CC_COMMAND_RING_STOPPED on success and USB_TIMEOUT on failure.
 */

int
xhci_wait_for_command_aborted(xhci_t *const xhci, const trb_t *const address)
{
	/*
	 * Specification says that something might be seriously wrong, if
	 * we don't get a response after 5s. Still, let the caller decide,
	 * what to do then.
	 */
	unsigned long timeout_us = USB_MAX_PROCESSING_TIME_US; /* 5s */
	int cc = USB_TIMEOUT;
	/*
	 * Expects two command completion events:
	 * The first with CC == COMMAND_ABORTED should point to address
	 * (not present if command was not running),
	 * the second with CC == COMMAND_RING_STOPPED should point to new dq.
	 */
	while (xhci_wait_for_event_type(xhci, TRB_EV_CMD_CMPL, &timeout_us)) {
		if ((xhci->er.cur->ptr_low == virt_to_phys(address)) &&
		    (xhci->er.cur->ptr_high == 0)) {
			cc = TRB_GET(CC, xhci->er.cur);
			xhci_advance_event_ring(xhci);
			break;
		}

		xhci_handle_command_completion_event(xhci);
	}
	if (timeout_us == 0) {
		xhci_debug("Warning: Timed out waiting for "
			   "COMMAND_ABORTED or COMMAND_RING_STOPPED.\n");
		goto update_and_return;
	}
	if (cc == CC_COMMAND_RING_STOPPED) {
		/* There may not have been a command to abort. */
		goto update_and_return;
	}

	timeout_us = USB_MAX_PROCESSING_TIME_US; /* 5s */
	while (xhci_wait_for_event_type(xhci, TRB_EV_CMD_CMPL, &timeout_us)) {
		if (TRB_GET(CC, xhci->er.cur) == CC_COMMAND_RING_STOPPED) {
			cc = CC_COMMAND_RING_STOPPED;
			xhci_advance_event_ring(xhci);
			break;
		}

		xhci_handle_command_completion_event(xhci);
	}
	if (timeout_us == 0)
		xhci_debug("Warning: Timed out "
			   "waiting for COMMAND_RING_STOPPED.\n");

update_and_return:
	xhci_update_event_dq(xhci);
	return cc;
}

/*
 * returns cc of command in question (pointed to by `address`)
 * caller should abort command if cc is USB_TIMEOUT
 */
int
xhci_wait_for_command_done(xhci_t *const xhci,
			   const trb_t *const address,
			   const int clear_event)
{
	unsigned long timeout_us = USB_MAX_PROCESSING_TIME_US; /* 5s */
	int cc = USB_TIMEOUT;
	while (xhci_wait_for_event_type(xhci, TRB_EV_CMD_CMPL, &timeout_us)) {
		if ((xhci->er.cur->ptr_low == virt_to_phys(address)) &&
				(xhci->er.cur->ptr_high == 0)) {
			cc = TRB_GET(CC, xhci->er.cur);
			break;
		}

		xhci_handle_command_completion_event(xhci);
	}
	if (!timeout_us) {
		xhci_debug("Warning: Timed out waiting for TRB_EV_CMD_CMPL.\n");
	} else if (clear_event) {
		xhci_advance_event_ring(xhci);
	}
	xhci_update_event_dq(xhci);
	return cc;
}

/* returns amount of bytes transferred on success, negative CC on error */
int
xhci_wait_for_transfer(xhci_t *const xhci, const int slot_id, const int ep_id,
		       unsigned long timeout_us)
{
	xhci_spew("Waiting for transfer on ID %d EP %d\n", slot_id, ep_id);
	int ret = USB_TIMEOUT;
	while (xhci_wait_for_event_type(xhci, TRB_EV_TRANSFER, &timeout_us)) {
		if (TRB_GET(ID, xhci->er.cur) == slot_id &&
				TRB_GET(EP, xhci->er.cur) == ep_id) {
			ret = -TRB_GET(CC, xhci->er.cur);
			if (ret == -CC_SUCCESS || ret == -CC_SHORT_PACKET)
				ret = TRB_GET(EVTL, xhci->er.cur);
			xhci_advance_event_ring(xhci);
			break;
		}

		xhci_handle_transfer_event(xhci);
	}
	if (!timeout_us)
		xhci_debug("Warning: Timed out waiting for TRB_EV_TRANSFER.\n");
	xhci_update_event_dq(xhci);
	return ret;
}

//#define XHCI_SPEW_DEBUG


static u32
xhci_gen_route(xhci_t *const xhci, const int hubport, const int hubaddr)
{
	if (!hubaddr)
		return 0;
	u32 route_string = SC_GET(ROUTE, xhci->dev[hubaddr].ctx.slot);
	int i;
	for (i = 0; i < 20; i += 4) {
		if (!(route_string & (0xf << i))) {
			route_string |= (hubport & 0xf) << i;
			break;
		}
	}
	return route_string;
}

static int
xhci_get_rh_port(xhci_t *const xhci, const int hubport, const int hubaddr)
{
	if (!hubaddr)
		return hubport;
	return SC_GET(RHPORT, xhci->dev[hubaddr].ctx.slot);
}

static int
xhci_get_tt(xhci_t *const xhci, const usb_speed speed,
	    const int hubport, const int hubaddr,
	    int *const tt, int *const tt_port)
{
	if (!hubaddr)
		return 0;
	const slotctx_t *const slot = xhci->dev[hubaddr].ctx.slot;
	if ((*tt = SC_GET(TTID, slot))) {
		*tt_port = SC_GET(TTPORT, slot);
	} else if (speed < HIGH_SPEED &&
			SC_GET(SPEED1, slot) - 1 == HIGH_SPEED) {
		*tt = hubaddr;
		*tt_port = hubport;
	}
	if (hubaddr)
		kprintf(0, "[xhci] TT: устройство speed=%d за хабом %d порт %d -> TT %d порт %d\r\n",
			(int)speed, hubaddr, hubport, *tt, *tt_port);
	return *tt != 0;
}

static void
xhci_reap_slots(xhci_t *const xhci, int skip_slot)
{
	int i;

	xhci_debug("xHC resource shortage, trying to reap old slots...\n");
	for (i = 1; i <= xhci->max_slots_en; i++) {
		if (i == skip_slot)
			continue;	/* don't reap slot we were working on */
		if (xhci->dev[i].transfer_rings[1])
			continue;	/* slot still in use */
		if (!xhci->dev[i].ctx.raw)
			continue;	/* slot already disabled */

		const int cc = xhci_cmd_disable_slot(xhci, i);
		if (cc != CC_SUCCESS)
			xhci_debug("Failed to disable slot %d: %d\n", i, cc);
		else
			xhci_spew("Successfully reaped slot %d\n", i);
		xhci->dcbaa[i] = 0;
		ud_free(xhci->dev[i].ctx.raw);
		xhci->dev[i].ctx.raw = NULL;
	}
}

static inputctx_t *
xhci_make_inputctx(const size_t ctxsize)
{
	int i;
	const size_t size = (1 + NUM_EPS) * ctxsize;
	inputctx_t *const ic = malloc(sizeof(*ic));
	void *dma_buffer = dma_memalign(64, size);

	if (!ic || !dma_buffer) {
		ud_free(ic);
		ud_free(dma_buffer);
		return NULL;
	}

	memset(dma_buffer, 0, size);
	ic->drop = dma_buffer + 0;
	ic->add = dma_buffer + 4;
	dma_buffer += ctxsize;
	for (i = 0; i < NUM_EPS; i++, dma_buffer += ctxsize)
		ic->dev.ep[i] = dma_buffer;

	return ic;
}

usbdev_t *
xhci_set_address(hci_t *controller, usb_speed speed, int hubport, int hubaddr)
{
	xhci_t *const xhci = XHCI_INST(controller);
	const size_t ctxsize = CTXSIZE(xhci);
	devinfo_t *di = NULL;
	usbdev_t *dev = NULL;
	int i;

	inputctx_t *const ic = xhci_make_inputctx(ctxsize);
	transfer_ring_t *const tr = malloc(sizeof(*tr));
	if (tr)
		tr->ring = xhci_align(16, TRANSFER_RING_SIZE * sizeof(trb_t));
	if (!ic || !tr || !tr->ring) {
		xhci_debug("Out of memory\n");
		goto _free_return;
	}

	int slot_id;
	int cc = xhci_cmd_enable_slot(xhci, &slot_id);
	if (cc == CC_NO_SLOTS_AVAILABLE) {
		xhci_reap_slots(xhci, 0);
		cc = xhci_cmd_enable_slot(xhci, &slot_id);
	}
	if (cc != CC_SUCCESS) {
		xhci_debug("Enable slot failed: %d\n", cc);
		goto _free_return;
	} else {
		xhci_debug("Enabled slot %d\n", slot_id);
	}

	di = &xhci->dev[slot_id];
	memset(di, 0, sizeof(*di));
	void *dma_buffer = dma_memalign(64, NUM_EPS * ctxsize);
	if (!dma_buffer)
		goto _disable_return;
	memset(dma_buffer, 0, NUM_EPS * ctxsize);
	for (i = 0; i < NUM_EPS; i++, dma_buffer += ctxsize)
		di->ctx.ep[i] = dma_buffer;

	*ic->add = (1 << 0) /* Slot Context */ | (1 << 1) /* EP0 Context */;

	SC_SET(ROUTE,	ic->dev.slot, xhci_gen_route(xhci, hubport, hubaddr));
	SC_SET(SPEED1,	ic->dev.slot, speed + 1);
	SC_SET(CTXENT,	ic->dev.slot, 1); /* the endpoint 0 context */
	SC_SET(RHPORT,	ic->dev.slot, xhci_get_rh_port(xhci, hubport, hubaddr));

	int tt = 0;
	int tt_port = 0;
	if (xhci_get_tt(xhci, speed, hubport, hubaddr, &tt, &tt_port)) {
		xhci_debug("TT for %d: %d[%d]\n", slot_id, tt, tt_port);
		SC_SET(MTT, ic->dev.slot, SC_GET(MTT, xhci->dev[tt].ctx.slot));
		SC_SET(TTID, ic->dev.slot, tt);
		SC_SET(TTPORT, ic->dev.slot, tt_port);
	}

	di->transfer_rings[1] = tr;
	xhci_init_cycle_ring(tr, TRANSFER_RING_SIZE);

	ic->dev.ep0->tr_dq_low	= virt_to_phys(tr->ring);
	ic->dev.ep0->tr_dq_high	= 0;
	EC_SET(TYPE,	ic->dev.ep0, EP_CONTROL);
	EC_SET(AVRTRB,	ic->dev.ep0, 8);
	EC_SET(MPS,	ic->dev.ep0, speed_to_default_mps(speed));
	EC_SET(CERR,	ic->dev.ep0, 3);
	EC_SET(DCS,	ic->dev.ep0, 1);

	xhci->dcbaa[slot_id] = virt_to_phys(di->ctx.raw);

	cc = xhci_cmd_address_device(xhci, slot_id, ic);
	if (cc == CC_RESOURCE_ERROR) {
		xhci_reap_slots(xhci, slot_id);
		cc = xhci_cmd_address_device(xhci, slot_id, ic);
	}
	if (cc != CC_SUCCESS) {
		xhci_debug("Address device failed: %d\n", cc);
		goto _disable_return;
	} else {
		xhci_debug("Addressed device %d (USB: %d)\n",
			  slot_id, SC_GET(UADDR, di->ctx.slot));
	}
	mdelay(SET_ADDRESS_MDELAY);

	dev = init_device_entry(controller, slot_id);
	if (!dev)
		goto _disable_return;

	dev->address = slot_id;
	dev->hub = hubaddr;
	dev->port = hubport;
	dev->speed = speed;
	dev->endpoints[0].dev = dev;
	dev->endpoints[0].endpoint = 0;
	dev->endpoints[0].toggle = 0;
	dev->endpoints[0].direction = SETUP;
	dev->endpoints[0].type = CONTROL;

	u8 buf[8];
	if (get_descriptor(dev, gen_bmRequestType(device_to_host, standard_type,
		dev_recp), DT_DEV, 0, buf, sizeof(buf)) != sizeof(buf)) {
		usb_debug("first get_descriptor(DT_DEV) failed\n");
		goto _disable_return;
	}

	dev->endpoints[0].maxpacketsize = usb_decode_mps0(speed, buf[7]);
	if (dev->endpoints[0].maxpacketsize != speed_to_default_mps(speed)) {
		memset((void *)ic->dev.ep0, 0x00, ctxsize);
		*ic->add = (1 << 1); /* EP0 Context */
		EC_SET(MPS, ic->dev.ep0, dev->endpoints[0].maxpacketsize);
		cc = xhci_cmd_evaluate_context(xhci, slot_id, ic);
		if (cc == CC_RESOURCE_ERROR) {
			xhci_reap_slots(xhci, slot_id);
			cc = xhci_cmd_evaluate_context(xhci, slot_id, ic);
		}
		if (cc != CC_SUCCESS) {
			xhci_debug("Context evaluation failed: %d\n", cc);
			goto _disable_return;
		}
	}

	goto _free_ic_return;

_disable_return:
	xhci_cmd_disable_slot(xhci, slot_id);
	xhci->dcbaa[slot_id] = 0;
	usb_detach_device(controller, slot_id);
	dev = NULL;
_free_return:
	if (tr)
		ud_free((void *)tr->ring);
	ud_free(tr);
	if (di) {
		ud_free(di->ctx.raw);
		di->ctx.raw = 0;
	}
_free_ic_return:
	if (ic)
		ud_free(ic->raw);
	ud_free(ic);
	return dev;
}

static int
xhci_finish_hub_config(usbdev_t *const dev, inputctx_t *const ic)
{
	int type = is_usb_speed_ss(dev->speed) ? 0x2a : 0x29; /* similar enough */
	hub_descriptor_t desc;

	if (get_descriptor(dev, gen_bmRequestType(device_to_host, class_type,
		dev_recp), type, 0, &desc, sizeof(desc)) != sizeof(desc)) {
		xhci_debug("Failed to fetch hub descriptor\n");
		return COMMUNICATION_ERROR;
	}

	SC_SET(HUB,	ic->dev.slot, 1);
	SC_SET(MTT,	ic->dev.slot, 0); /* No support for Multi-TT */
	SC_SET(NPORTS,	ic->dev.slot, desc.bNbrPorts);
	if (dev->speed == HIGH_SPEED)
		SC_SET(TTT, ic->dev.slot,
		       (desc.wHubCharacteristics >> 5) & 0x0003);

	return 0;
}

static size_t
xhci_bound_interval(const endpoint_t *const ep)
{
	if ((ep->dev->speed == LOW_SPEED &&
			(ep->type == ISOCHRONOUS ||
			 ep->type == INTERRUPT)) ||
		(ep->dev->speed == FULL_SPEED &&
			 ep->type == INTERRUPT))
	{
		if (ep->interval < 3)
			return 3;
		else if (ep->interval > 11)
			return 11;
		else
			return ep->interval;
	} else {
		if (ep->interval < 0)
			return 0;
		else if (ep->interval > 15)
			return 15;
		else
			return ep->interval;
	}
}

static int
xhci_finish_ep_config(const endpoint_t *const ep, inputctx_t *const ic)
{
	xhci_t *const xhci = XHCI_INST(ep->dev->controller);
	const int ep_id = xhci_ep_id(ep);
	xhci_debug("ep_id: %d\n", ep_id);
	if (ep_id <= 1 || 32 <= ep_id)
		return DRIVER_ERROR;

	transfer_ring_t *const tr = malloc(sizeof(*tr));
	if (tr)
		tr->ring = xhci_align(16, TRANSFER_RING_SIZE * sizeof(trb_t));
	if (!tr || !tr->ring) {
		ud_free(tr);
		xhci_debug("Out of memory\n");
		return OUT_OF_MEMORY;
	}
	xhci->dev[ep->dev->address].transfer_rings[ep_id] = tr;
	xhci_init_cycle_ring(tr, TRANSFER_RING_SIZE);

	*ic->add |= (1 << ep_id);
	if (SC_GET(CTXENT, ic->dev.slot) < ep_id)
		SC_SET(CTXENT, ic->dev.slot, ep_id);

	epctx_t *const epctx = ic->dev.ep[ep_id];
	xhci_debug("Filling epctx (@%p)\n", epctx);
	epctx->tr_dq_low	= virt_to_phys(tr->ring);
	epctx->tr_dq_high	= 0;
	EC_SET(INTVAL,	epctx, xhci_bound_interval(ep));
	EC_SET(CERR,	epctx, 3);
	EC_SET(TYPE,	epctx, ep->type | ((ep->direction != OUT) << 2));
	EC_SET(MPS,	epctx, ep->maxpacketsize);
	EC_SET(DCS,	epctx, 1);
	size_t avrtrb;
	switch (ep->type) {
		case BULK: case ISOCHRONOUS:	avrtrb = 3 * 1024; break;
		case INTERRUPT:			avrtrb =     1024; break;
		default:			avrtrb =        8; break;
	}
	EC_SET(AVRTRB,	epctx, avrtrb);
	EC_SET(MXESIT,  epctx, EC_GET(MPS, epctx) * EC_GET(MBS, epctx));

	if (0) {
		/* The MTK xHCI defines some extra SW parameters which are
		 * put into reserved DWs in Slot and Endpoint Contexts for
		 * synchronous endpoints. But for non-isochronous transfers,
		 * it is enough to set the following two fields to 1, and others
		 * are set to 0.
		 */
		EC_SET(BPKTS, epctx, 1);
		EC_SET(BBM, epctx, 1);
	}
	return 0;
}

int
xhci_finish_device_config(usbdev_t *const dev)
{
	xhci_t *const xhci = XHCI_INST(dev->controller);
	int slot_id = dev->address;
	devinfo_t *const di = &xhci->dev[slot_id];

	int i, ret = 0;

	inputctx_t *const ic = xhci_make_inputctx(CTXSIZE(xhci));
	if (!ic) {
		xhci_debug("Out of memory\n");
		return OUT_OF_MEMORY;
	}

	*ic->add = (1 << 0); /* Slot Context */

	xhci_dump_slotctx(di->ctx.slot);
	ic->dev.slot->f1 = di->ctx.slot->f1;
	ic->dev.slot->f2 = di->ctx.slot->f2;
	ic->dev.slot->f3 = di->ctx.slot->f3;
	/* f4 *must* be 0 in the Input Context... yeah, it's weird, I know. */

	if (dev->descriptor->bDeviceClass == 0x09) {
		ret = xhci_finish_hub_config(dev, ic);
		if (ret)
			goto _free_return;
	}

	for (i = 1; i < dev->num_endp; ++i) {
		ret = xhci_finish_ep_config(&dev->endpoints[i], ic);
		if (ret)
			goto _free_ep_ctx_return;
	}

	xhci_dump_inputctx(ic);

	const int config_id = dev->configuration->bConfigurationValue;
	xhci_debug("config_id: %d\n", config_id);
	int cc = xhci_cmd_configure_endpoint(xhci, slot_id, config_id, ic);
	if (cc == CC_RESOURCE_ERROR || cc == CC_BANDWIDTH_ERROR) {
		xhci_reap_slots(xhci, slot_id);
		cc = xhci_cmd_configure_endpoint(xhci, slot_id, config_id, ic);
	}
	if (cc != CC_SUCCESS) {
		xhci_debug("Configure endpoint failed: %d\n", cc);
		ret = CONTROLLER_ERROR;
		goto _free_ep_ctx_return;
	} else {
		xhci_debug("Endpoints configured\n");
	}

	goto _free_return;

_free_ep_ctx_return:
	for (i = 2; i < 31; ++i) {
		if (di->transfer_rings[i])
			ud_free((void *)di->transfer_rings[i]->ring);
		ud_free(di->transfer_rings[i]);
		di->transfer_rings[i] = NULL;
	}
_free_return:
	ud_free(ic->raw);
	ud_free(ic);
	return ret;
}

void
xhci_destroy_dev(hci_t *const controller, const int slot_id)
{
	xhci_t *const xhci = XHCI_INST(controller);

	if (slot_id <= 0 || slot_id > xhci->max_slots_en)
		return;

	inputctx_t *const ic = xhci_make_inputctx(CTXSIZE(xhci));
	if (!ic) {
		xhci_debug("Out of memory, leaking resources!\n");
		return;
	}
	const int num_eps = controller->devices[slot_id]->num_endp;
	*ic->add = 0;	/* Leave Slot/EP0 state as it is for now. */
	*ic->drop = (1 << num_eps) - 1;	/* Drop all endpoints we can. */
	*ic->drop &= ~(1 << 1 | 1 << 0); /* Not allowed to drop EP0 or Slot. */
	int cc = xhci_cmd_evaluate_context(xhci, slot_id, ic);
	ud_free(ic->raw);
	ud_free(ic);
	if (cc != CC_SUCCESS)
		xhci_debug("Failed to quiesce slot %d: %d\n", slot_id, cc);
	cc = xhci_cmd_stop_endpoint(xhci, slot_id, 1);
	if (cc != CC_SUCCESS)
		xhci_debug("Failed to stop EP0 on slot %d: %d\n", slot_id, cc);

	int i;
	devinfo_t *const di = &xhci->dev[slot_id];
	for (i = 1; i < num_eps; ++i) {
		if (di->transfer_rings[i])
			ud_free((void *)di->transfer_rings[i]->ring);
		ud_free(di->transfer_rings[i]);
		ud_free(di->interrupt_queues[i]);
	}

	xhci_spew("Stopped slot %d, but not disabling it yet.\n", slot_id);
	di->transfer_rings[1] = NULL;
}
/* ===================================================================== */
/* Клей UltraDesktop поверх ядра libpayload: root hub (PORTSC),          */
/* внешние хабы, классы HID и MSC, поток обслуживания.                   */
/* ===================================================================== */

static uint64_t ud_now_ms(void) { return sched_get_time_ns() / 1000000ull; }

static int ud_ctrl(usbdev_t *dev, u8 reqtype, u8 req, u16 value, u16 index,
                   u16 len, void *data) {
    dev_req_t r;
    r.bmRequestType = reqtype;
    r.bRequest = req;
    r.wValue = value;
    r.wIndex = index;
    r.wLength = len;
    direction_t dir = (reqtype & 0x80) ? IN : OUT;
    return dev->controller->control(dev, dir, (int)sizeof(r), &r, (int)len,
                                    (u8 *)data);
}

static void ud_klog_dev(usbdev_t *dev) {
    static const char *spd[] = { "FS", "LS", "HS", "SS", "SS+" };
    int s = (int)dev->speed;
    const char *sn = (s >= 0 && s <= 4) ? spd[s] : "?";
    kprintf(0, "[xhci] устройство слот %d: VID=%04x PID=%04x класс=%02x %s порт %d\r\n",
            dev->address,
            dev->descriptor ? dev->descriptor->idVendor : 0,
            dev->descriptor ? dev->descriptor->idProduct : 0,
            dev->descriptor ? dev->descriptor->bDeviceClass : 0,
            sn, dev->port);
}

/* --- структуры клея --- */

typedef struct { int nports; } ud_root_t;

typedef struct ud_hub {
    usbdev_t *dev;
    int nports;
    int depth;
    int is_root;
    usbdev_t **children;
    uint32_t *fails;
    uint64_t *next_try;
    struct ud_hub *next;
} ud_hub_t;

static ud_hub_t *g_hubs;

typedef struct {
    int num;
    int cls, sub, prot;
    int ep_first;      /* индекс первого endpoint в dev->endpoints */
    int ep_count;
    int hid_report_len;
} ud_iface_t;

static void ud_destroy_dev(usbdev_t *dev);
static usbdev_t *ud_enumerate_port(hci_t *controller, ud_hub_t *hub, int port);
static void ud_hid_init_iface(usbdev_t *dev, ud_iface_t *iface);
static void ud_msc_init_iface(usbdev_t *dev, ud_iface_t *iface);

static ud_hub_t *ud_hub_of(usbdev_t *dev) {
    for (ud_hub_t *h = g_hubs; h; h = h->next)
        if (h->dev == dev) return h;
    return NULL;
}

static int ud_hub_alive(ud_hub_t *h) {
    for (ud_hub_t *x = g_hubs; x; x = x->next)
        if (x == h) return 1;
    return 0;
}

static void ud_hub_link(ud_hub_t *h) {
    h->next = g_hubs;
    g_hubs = h;
}

static ud_hub_t *ud_hub_new(usbdev_t *dev, int nports, int depth, int is_root) {
    ud_hub_t *h = (ud_hub_t *)malloc(sizeof(*h));
    if (!h) return NULL;
    memset(h, 0, sizeof(*h));
    h->dev = dev;
    h->nports = nports;
    h->depth = depth;
    h->is_root = is_root;
    if (nports > 0) {
        h->children = (usbdev_t **)malloc((size_t)nports * sizeof(void *));
        h->fails = (uint32_t *)malloc((size_t)nports * sizeof(uint32_t));
        h->next_try = (uint64_t *)malloc((size_t)nports * sizeof(uint64_t));
        if (h->children) memset(h->children, 0, (size_t)nports * sizeof(void *));
        if (h->fails) memset(h->fails, 0, (size_t)nports * sizeof(uint32_t));
        if (h->next_try) memset(h->next_try, 0, (size_t)nports * sizeof(uint64_t));
    }
    ud_hub_link(h);
    return h;
}

static void ud_hub_unlink(ud_hub_t *h) {
    ud_hub_t **pp = &g_hubs;
    while (*pp) {
        if (*pp == h) { *pp = h->next; break; }
        pp = &(*pp)->next;
    }
}

/* --- root hub: операции с PORTSC (адаптация libpayload xhci_rh.c) --- */

static volatile u32 *ud_portsc(usbdev_t *dev, int port) {
    xhci_t *xhci = XHCI_INST(dev->controller);
    return &xhci->opreg->prs[port - 1].portsc;
}

void xhci_rh_init(usbdev_t *dev) {
    ud_root_t *r = (ud_root_t *)malloc(sizeof(*r));
    int n = 0;
    if (r) {
        xhci_t *xhci = XHCI_INST(dev->controller);
        memset(r, 0, sizeof(*r));
        n = (int)CAP_GET(MAXPORTS, xhci->capreg);
        r->nports = n;
    }
    dev->data = r;
    kprintf(0, "[xhci] root hub: портов %d\r\n", n);
}

static usb_speed ud_rh_port_speed(usbdev_t *dev, int port) {
    volatile u32 *ps = ud_portsc(dev, port);
    u32 sc = *ps;
    if (!(sc & PORTSC_PED)) return UNKNOWN_SPEED;
    int v = (int)((sc & PORTSC_PORT_SPEED_MASK) >> PORTSC_PORT_SPEED_START) - 1;
    if (v < 0) v = 0;
    if (v > 4) v = 4;
    return (usb_speed)v;
}

static int ud_rh_reset_port(usbdev_t *dev, int port) {
    volatile u32 *ps = ud_portsc(dev, port);
    *ps = (*ps & PORTSC_RW_MASK) | PORTSC_PR;
    uint64_t t0 = ud_now_ms();
    while (*ps & PORTSC_PR) {
        if (ud_now_ms() - t0 > 150) {
            kprintf(0, "[xhci] root порт %d: сброс завис\r\n", port);
            return -1;
        }
        sched_sleep_ms(1);
    }
    *ps = (*ps & PORTSC_RW_MASK) | PORTSC_PRC | PORTSC_WRC;
    return 0;
}

/* --- внешние хабы: классовые запросы --- */

#define UD_HUB_GET_STATUS   0
#define UD_HUB_CLEAR_FEAT   1
#define UD_HUB_SET_FEAT     3
#define UD_HUB_PORT_RESET   4
#define UD_HUB_PORT_POWER   8
#define UD_HUB_C_CONN       16
#define UD_HUB_C_RESET      20

static int ud_hub_port_status(usbdev_t *hub, int port, uint16_t *st, uint16_t *ch) {
    u8 buf[4];
    int n = ud_ctrl(hub,
                    gen_bmRequestType(device_to_host, class_type, other_recp),
                    UD_HUB_GET_STATUS, 0, (u16)port, 4, buf);
    if (n < 4) return -1;
    *st = (uint16_t)(buf[0] | (buf[1] << 8));
    *ch = (uint16_t)(buf[2] | (buf[3] << 8));
    return 0;
}

static int ud_hub_feature(usbdev_t *hub, int set, u16 feature, int port) {
    return ud_ctrl(hub,
                   gen_bmRequestType(host_to_device, class_type, other_recp),
                   (u8)(set ? UD_HUB_SET_FEAT : UD_HUB_CLEAR_FEAT),
                   feature, (u16)port, 0, NULL);
}

static int ud_hub_reset_port(usbdev_t *hub, int port) {
    if (ud_hub_feature(hub, 1, UD_HUB_PORT_RESET, port) < 0) return -1;
    uint64_t t0 = ud_now_ms();
    for (;;) {
        uint16_t st, ch;
        if (ud_hub_port_status(hub, port, &st, &ch) != 0) return -1;
        if ((ch & (1u << 4)) || !(st & (1u << 4))) {
            if (ch & (1u << 4))
                ud_hub_feature(hub, 0, UD_HUB_C_RESET, port);
            break;
        }
        if (ud_now_ms() - t0 > 1000) return -1;
        sched_sleep_ms(2);
    }
    return 0;
}

static usb_speed ud_hub_speed_hint(usbdev_t *hub, int port) {
    uint16_t st, ch;
    if (ud_hub_port_status(hub, port, &st, &ch) != 0) return UNKNOWN_SPEED;
    if (!(st & 0x0001)) return UNKNOWN_SPEED;
    if (is_usb_speed_ss(hub->speed))
        return hub->speed;   /* SS-хаб: только устройства его скорости (usbhub.c) */
    int v = (st >> 9) & 3;   /* 0=FS 1=LS 2=HS 3=invalid */
    if (v == 3) return UNKNOWN_SPEED;
    return (usb_speed)v;
}

/* --- унифицированные операции с формами портов --- */

static int ud_port_connected(ud_hub_t *h, int port) {
    if (h->is_root) {
        return (*ud_portsc(h->dev, port) & PORTSC_CCS) ? 1 : 0;
    }
    uint16_t st, ch;
    if (ud_hub_port_status(h->dev, port, &st, &ch) != 0) return -1;
    return (st & 0x0001) ? 1 : 0;
}

static usb_speed ud_port_speed(ud_hub_t *h, int port) {
    if (h->is_root) return ud_rh_port_speed(h->dev, port);
    return ud_hub_speed_hint(h->dev, port);
}

static int ud_port_reset(ud_hub_t *h, int port) {
    if (h->is_root) return ud_rh_reset_port(h->dev, port);
    return ud_hub_reset_port(h->dev, port);
}

static void ud_port_power(ud_hub_t *h, int port) {
    if (h->is_root) {
        volatile u32 *ps = ud_portsc(h->dev, port);
        u32 sc = *ps;
        if (!(sc & PORTSC_PP))
            *ps = (sc & PORTSC_RW_MASK) | PORTSC_PP;
    } else {
        ud_hub_feature(h->dev, 1, UD_HUB_PORT_POWER, port);
    }
}

/* --- разбор конфигурационного дескриптора --- */

static int ud_parse_config(usbdev_t *dev, u8 *cfg, int len,
                           ud_iface_t *ifaces, int max_ifaces) {
    dev->num_endp = 1;   /* endpoints[0] (EP0) уже заполнен xhci_set_address */
    int niface = 0;
    ud_iface_t *cur = NULL;
    int off = 0;
    while (off + 2 <= len) {
        int dlen = cfg[off];
        int dtype = cfg[off + 1];
        if (dlen < 2) break;
        if (off + dlen > len) dlen = len - off;
        if (dtype == 4 && dlen >= 8) {           /* interface */
            if (niface < max_ifaces) {
                cur = &ifaces[niface++];
                memset(cur, 0, sizeof(*cur));
                cur->num = cfg[off + 2];
                cur->ep_count = cfg[off + 4];
                cur->cls = cfg[off + 5];
                cur->sub = cfg[off + 6];
                cur->prot = cfg[off + 7];
                cur->ep_first = dev->num_endp;
            } else {
                cur = NULL;
            }
        } else if (dtype == 5 && dlen >= 7) {    /* endpoint */
            u8 addr = cfg[off + 2];
            u8 attr = cfg[off + 3];
            u16 mps = (u16)(cfg[off + 4] | (cfg[off + 5] << 8));
            if (cur && dev->num_endp < 32) {
                endpoint_t *ep = &dev->endpoints[dev->num_endp++];
                memset(ep, 0, sizeof(*ep));
                ep->dev = dev;
                ep->endpoint = addr;   /* полный байт, как в libpayload usb.c */
                ep->direction = (addr & 0x80) ? IN : OUT;
                ep->type = (endpoint_type)(attr & 3);
                ep->maxpacketsize = mps;   /* полный wMaxPacketSize, как в usb.c */
                if (ep->maxpacketsize == 0) ep->maxpacketsize = 8;
                ep->interval = usb_decode_interval(dev->speed, ep->type, cfg[off + 6]);
                ep->toggle = 0;
            }
        } else if (dtype == 0x21 && dlen >= 9) { /* HID descriptor */
            if (cur)
                cur->hid_report_len = cfg[off + 7] | (cfg[off + 8] << 8);
        }
        off += dlen;
    }
    return niface;
}

static int ud_read_hub_nports(usbdev_t *dev) {
    int type = is_usb_speed_ss(dev->speed) ? 0x2A : 0x29;
    u8 hdr[3];
    int n = get_descriptor(dev,
                           gen_bmRequestType(device_to_host, class_type, dev_recp),
                           type, 0, hdr, 3);
    if (n < 3) return 0;
    return hdr[2];
}

/* --- перечисление устройства на порту хаба --- */

static usbdev_t *ud_enumerate_port(hci_t *controller, ud_hub_t *hub, int port) {
    usbdev_t *hubdev = hub->dev;

    ud_port_power(hub, port);
    sched_sleep_ms(10);
    /* debounce (generic_hub.c): устройство должно быть стабильно подключено */
    sched_sleep_ms(100);
    if (ud_port_connected(hub, port) != 1) return NULL;
    ud_port_reset(hub, port);
    sched_sleep_ms(10);   /* reset recovery (usb20 7.1.7.5) */

    /* дать устройству подняться и перечитать подсказку скорости */
    usb_speed hints[6];
    int nh = 0;
    usb_speed hint = UNKNOWN_SPEED;
    {
        uint64_t t0 = ud_now_ms();
        while (ud_now_ms() - t0 < 500) {
            hint = ud_port_speed(hub, port);
            if (hint != UNKNOWN_SPEED) break;
            sched_sleep_ms(2);
        }
    }
    if (hint != UNKNOWN_SPEED) hints[nh++] = hint;
    {
        static const usb_speed all[] = {
            SUPER_SPEED, SUPER_SPEED_PLUS, HIGH_SPEED, FULL_SPEED, LOW_SPEED
        };
        for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); ++i) {
            int dup = 0;
            for (int j = 0; j < nh; ++j)
                if (hints[j] == all[i]) dup = 1;
            if (!dup) hints[nh++] = all[i];
        }
    }

    for (int hi = 0; hi < nh; ++hi) {
        usbdev_t *dev = controller->set_address(controller, hints[hi],
                                                port, hubdev->address);
        if (!dev) {
            kprintf(0, "[xhci] хаб %d порт %d: set_address(speed=%d) не удался\r\n",
                    hubdev->address, port, (int)hints[hi]);
            continue;
        }
        kprintf(0, "[xhci] адресовано (слот %d, скорость %d, хаб %d порт %d)\r\n",
                dev->address, (int)hints[hi], hubdev->address, port);

        u8 dbuf[18];
        int n = get_descriptor(dev,
                               gen_bmRequestType(device_to_host, standard_type, dev_recp),
                               DT_DEV, 0, dbuf, 18);
        if (n < 18 || dbuf[1] != DT_DEV) {
            kprintf(0, "[xhci] слот %d: полный дескриптор не читается\r\n", dev->address);
            ud_destroy_dev(dev);
            continue;
        }
        dev->descriptor = (device_descriptor_t *)malloc(18);
        if (!dev->descriptor) { ud_destroy_dev(dev); return NULL; }
        memcpy(dev->descriptor, dbuf, 18);
        if (dev->descriptor->bNumConfigurations == 0) {
            kprintf(0, "[xhci] слот %d: нет конфигураций\r\n", dev->address);
            ud_destroy_dev(dev);
            continue;
        }

        /* конфигурация */
        u8 cfg9[9];
        n = get_descriptor(dev,
                           gen_bmRequestType(device_to_host, standard_type, dev_recp),
                           DT_CFG, 0, cfg9, 9);
        if (n < 9 || cfg9[1] != DT_CFG) { ud_destroy_dev(dev); continue; }
        int total = cfg9[2] | (cfg9[3] << 8);
        mdelay(1);   /* workaround из libpayload: часть устройств не готова сразу */
        if (total < 9 || total > 16384) total = 255;
        u8 *cfg = (u8 *)malloc((size_t)total);
        if (!cfg) { ud_destroy_dev(dev); return NULL; }
        n = get_descriptor(dev,
                           gen_bmRequestType(device_to_host, standard_type, dev_recp),
                           DT_CFG, 0, cfg, total);
        if (n < 9) { free(cfg); ud_destroy_dev(dev); continue; }
        dev->configuration = (configuration_descriptor_t *)cfg;

        ud_iface_t ifaces[8];
        int niface = ud_parse_config(dev, cfg, n, ifaces, 8);

        /* как в libpayload usb.c: сначала Configure Endpoint, потом SET_CONFIGURATION */
        int r = controller->finish_device_config(dev);
        if (r != 0) {
            kprintf(0, "[xhci] слот %d: finish_device_config не прошёл (%d)\r\n",
                    dev->address, r);
            ud_destroy_dev(dev);
            continue;
        }

        r = ud_ctrl(dev,
                    gen_bmRequestType(host_to_device, standard_type, dev_recp),
                    SET_CONFIGURATION,
                    dev->configuration->bConfigurationValue, 0, 0, NULL);
        if (r < 0) {
            kprintf(0, "[xhci] слот %d: SET_CONFIGURATION не прошёл (cc=%d)\r\n",
                    dev->address, -r);
            ud_destroy_dev(dev);
            continue;
        }

        ud_klog_dev(dev);

        if (dev->descriptor->bDeviceClass == 0x09 && is_usb_speed_ss(dev->speed)) {
            /* SET_HUB_DEPTH (usbhub.c): глубина = число хабов над этим */
            int depth = 0;
            usbdev_t *par = dev;
            while (par->hub > 0) {
                par = controller->devices[par->hub];
                if (!par) break;
                ++depth;
            }
            ud_ctrl(dev,
                    gen_bmRequestType(host_to_device, class_type, dev_recp),
                    0x0C /* SET_HUB_DEPTH */, (u16)depth, 0, 0, NULL);
        }

        if (dev->descriptor->bDeviceClass == 0x09 && hub->depth < 5) {
            int np = ud_read_hub_nports(dev);
            ud_hub_t *hh = ud_hub_new(dev, np, hub->depth + 1, 0);
            if (hh) {
                kprintf(0, "[xhci] хаб слот %d: портов %d\r\n", dev->address, np);
                /* Как generic_hub_init в libpayload: запитать все порты сразу.
                   Bus-powered хабы без питания портов не видят устройства
                   (Connection=0), и перечисление до них просто не доходит. */
                for (int p = 1; p <= np; ++p)
                    ud_hub_feature(dev, 1, UD_HUB_PORT_POWER, p);
                mdelay(20);
                for (int p = 1; p <= np; ++p) {
                    int conn = ud_port_connected(hh, p);
                    if (conn == 1) {
                        usbdev_t *child = ud_enumerate_port(controller, hh, p);
                        if (child) hh->children[p - 1] = child;
                        else hh->fails[p - 1] = 1;
                    } else {
                        kprintf(0, "[xhci] хаб %d порт %d: не подключено (статус %d)\r\n",
                                dev->address, p, conn);
                    }
                }
            }
        } else {
            for (int i = 0; i < niface; ++i) {
                ud_iface_t *it = &ifaces[i];
                if (it->cls == 3) {
                    ud_hid_init_iface(dev, it);
                } else if (it->cls == 8 && it->sub == 6) {
                    ud_msc_init_iface(dev, it);
                }
            }
        }
        return dev;
    }
    kprintf(0, "[xhci] хаб %d порт %d: перебрать устройства не удалось\r\n",
            hubdev->address, port);
    return NULL;
}

/* --- сканирование портов (connect/disconnect) --- */

static void ud_port_level(ud_hub_t *h, int port, int conn) {
    usbdev_t *child = h->children[port - 1];
    if (conn && !child) {
        if (ud_now_ms() < h->next_try[port - 1]) return;
        if (h->fails[port - 1] >= 4) return;
        usbdev_t *nd = ud_enumerate_port(h->dev->controller, h, port);
        if (nd) {
            h->children[port - 1] = nd;
            h->fails[port - 1] = 0;
        } else {
            h->fails[port - 1]++;
            h->next_try[port - 1] = ud_now_ms() + 2000;
        }
    } else if (!conn && child) {
        h->children[port - 1] = NULL;
        h->fails[port - 1] = 0;
        kprintf(0, "[xhci] слот %d отключён (хаб %d порт %d)\r\n",
                child->address, h->dev->address, port);
        ud_destroy_dev(child);
    }
}

static void ud_scan_hub(ud_hub_t *h) {
    if (!ud_hub_alive(h)) return;
    for (int port = 1; port <= h->nports; ++port) {
        if (!ud_hub_alive(h)) return;
        if (h->is_root) {
            volatile u32 *ps = ud_portsc(h->dev, port);
            u32 sc = *ps;
            int conn = (sc & PORTSC_CCS) ? 1 : 0;
            if (sc & (PORTSC_CSC | PORTSC_PRC | PORTSC_WRC | PORTSC_CEC))
                *ps = (sc & PORTSC_RW_MASK) | 0x00fe0000;
            ud_port_level(h, port, conn);
        } else {
            uint16_t st, ch;
            if (ud_hub_port_status(h->dev, port, &st, &ch) != 0) {
                if (++h->fails[port - 1] == 1)
                    kprintf(0, "[xhci] хаб %d порт %d: GET_STATUS ошибка\r\n",
                            h->dev->address, port);
                continue;
            }
            h->fails[port - 1] = 0;
            int conn = (st & 0x0001) ? 1 : 0;
            if (ch & 0x0001) ud_hub_feature(h->dev, 0, UD_HUB_C_CONN, port);
            if (ch & 0x0010) ud_hub_feature(h->dev, 0, UD_HUB_C_RESET, port);
            ud_port_level(h, port, conn);
            if (!conn && !h->children[port - 1] &&
                ud_now_ms() >= h->next_try[port - 1]) {
                /* порт обесточен (хаб мог сбросить питание) - подать снова */
                ud_hub_feature(h->dev, 1, UD_HUB_PORT_POWER, port);
                h->next_try[port - 1] = ud_now_ms() + 2000;
            }
        }
    }
}

/* --- HID: usage -> evdev --- */

static uint16_t ud_hid_keycode(uint16_t u) {
    static const uint16_t letters[26] = {
        30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38,
        50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44
    };
    if (u >= 0x04 && u <= 0x1D) return letters[u - 0x04];
    if (u >= 0x1E && u <= 0x26) return (uint16_t)(KEY_1 + (u - 0x1E));
    if (u >= 0x3A && u <= 0x43) return (uint16_t)(KEY_F1 + (u - 0x3A));
    if (u >= 0x59 && u <= 0x63) return (uint16_t)(KEY_KP1 + (u - 0x59));
    switch (u) {
        case 0x27: return KEY_0;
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
        case 0x64: return KEY_KP0;
        case 0x65: return KEY_KPDOT;
        case 0x67: return KEY_KPASTERISK;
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

/* --- HID: разбор report-дескриптора --- */

typedef struct {
    uint16_t page;
    uint16_t *usages;     /* по одному на элемент */
    uint32_t bitofs;
    uint8_t size;
    uint16_t count;
    uint8_t report_id;
    uint8_t is_var;
    int8_t is_signed;
} ud_hid_field_t;

typedef struct ud_hid {
    usbdev_t *dev;
    endpoint_t *ep;
    void *queue;
    int iface_num;
    int mouse;
    int boot;
    int has_id;
    int report_len;       /* байт с учётом report id */
    ud_hid_field_t *fields;
    int nfields;
    inout_device_t *inout;
    volatile int alive;
    volatile uint8_t led_pending;
    volatile int led_dirty;
    uint8_t led_sent;
    /* предыдущее состояние для диффа */
    uint16_t prev_usages[64];
    int nprev;
    uint8_t prev_mods;
    uint8_t prev_keys[6];
    uint8_t prev_btns;
    int seen_report;
    struct ud_hid *next;
} ud_hid_t;

static ud_hid_t *g_hids;

static int ud_hid_getbits(const u8 *rep, uint32_t bitofs, int size) {
    uint32_t v = 0;
    for (int i = 0; i < size && i < 32; ++i) {
        uint32_t bit = bitofs + (uint32_t)i;
        if (rep[bit >> 3] & (1u << (bit & 7))) v |= (1u << i);
    }
    return (int)v;
}

static int32_t ud_hid_getbits_signed(const u8 *rep, uint32_t bitofs, int size) {
    int32_t v = ud_hid_getbits(rep, bitofs, size);
    if (size > 0 && size < 32 && (v & (1 << (size - 1))))
        v -= (1 << size);
    return v;
}

static int32_t ud_hid_signext(uint32_t v, int nbytes) {
    int bits = nbytes * 8;
    if (bits > 0 && bits < 32 && (v & (1u << (bits - 1))))
        return (int32_t)v - (int32_t)(1u << bits);
    return (int32_t)v;
}

static int ud_hid_parse_report_desc(ud_hid_t *h, const u8 *desc, int len) {
    static uint32_t offsets[256];
    memset(offsets, 0, sizeof(offsets));
    uint16_t usage_page = 0;
    int32_t log_min = 0;
    uint32_t report_size = 0, report_count = 0;
    int cur_id = 0;
    uint16_t local_usages[256];
    int nlocal = 0;
    uint16_t usage_min = 0;
    int has_umin = 0;

    ud_hid_field_t *fields = NULL;
    int nfields = 0, cap = 0;

    int i = 0;
    while (i < len) {
        u8 b = desc[i++];
        int szcode = b & 3;
        int nbytes = (szcode == 3) ? 4 : szcode;
        int tag = (b >> 4) & 0xF;
        int typ = (b >> 2) & 3;
        if (i + nbytes > len) break;
        uint32_t val = 0;
        for (int k = 0; k < nbytes; ++k) val |= (uint32_t)desc[i + k] << (8 * k);
        i += nbytes;

        if (typ == 1) {           /* global */
            switch (tag) {
                case 0: usage_page = (uint16_t)val; break;
                case 1: log_min = ud_hid_signext(val, nbytes); break;
                case 7: report_size = val; break;
                case 8: cur_id = (int)val; if (cur_id) h->has_id = 1; break;
                case 9: report_count = val; break;
                default: break;
            }
        } else if (typ == 2) {    /* local */
            switch (tag) {
                case 0:
                    if (nlocal < 256) local_usages[nlocal++] = (uint16_t)val;
                    break;
                case 1: usage_min = (uint16_t)val; has_umin = 1; break;
                case 2: break;
                default: break;
            }
        } else if (typ == 0) {    /* main */
            if (tag == 8) {       /* Input */
                if (report_size && report_count) {
                    if (nfields >= cap) {
                        int ncap = cap ? cap * 2 : 16;
                        ud_hid_field_t *nf =
                            (ud_hid_field_t *)malloc((size_t)ncap * sizeof(*nf));
                        if (!nf) break;
                        if (fields) {
                            memcpy(nf, fields, (size_t)nfields * sizeof(*nf));
                            free(fields);
                        }
                        fields = nf;
                        cap = ncap;
                    }
                    ud_hid_field_t *f = &fields[nfields++];
                    memset(f, 0, sizeof(*f));
                    f->page = usage_page;
                    f->size = (uint8_t)report_size;
                    f->count = (uint16_t)report_count;
                    f->report_id = (uint8_t)cur_id;
                    f->is_var = (val & 0x02) ? 1 : 0;
                    f->is_signed = (log_min < 0) ? 1 : 0;
                    f->bitofs = offsets[cur_id & 255];
                    f->usages = (uint16_t *)malloc(
                        (size_t)report_count * sizeof(uint16_t));
                    for (uint32_t u = 0; u < report_count; ++u) {
                        uint16_t us;
                        if ((int)u < nlocal) us = local_usages[u];
                        else if (has_umin) us = (uint16_t)(usage_min + u);
                        else us = 0;
                        if (f->usages) f->usages[u] = us;
                    }
                    offsets[cur_id & 255] += report_size * report_count;
                }
            }
            nlocal = 0;
            has_umin = 0;
        }
    }

    h->fields = fields;
    h->nfields = nfields;
    int maxbits = 0;
    for (int k = 0; k < 256; ++k)
        if ((int)offsets[k] > maxbits) maxbits = (int)offsets[k];
    int plen = (maxbits + 7) / 8;
    h->report_len = plen + (h->has_id ? 1 : 0);
    return plen > 0 ? 0 : -1;
}

static void ud_hid_free_fields(ud_hid_t *h) {
    if (!h->fields) return;
    for (int i = 0; i < h->nfields; ++i) free(h->fields[i].usages);
    free(h->fields);
    h->fields = NULL;
    h->nfields = 0;
}

/* --- HID: инициация интерфейса --- */

static int ud_hid_set_leds_cb(inout_device_t *dev, uint8_t leds) {
    ud_hid_t *h = (ud_hid_t *)dev->priv;
    if (!h || !h->alive) return 0;
    h->led_pending = leds;
    __asm__ volatile("mfence" ::: "memory");
    h->led_dirty = 1;
    return 0;
}

static void ud_hid_init_iface(usbdev_t *dev, ud_iface_t *iface) {
    endpoint_t *ep = NULL;
    for (int i = iface->ep_first; i < iface->ep_first + iface->ep_count; ++i) {
        if (i < 0 || i >= dev->num_endp) continue;
        endpoint_t *e = &dev->endpoints[i];
        if (e->type == INTERRUPT && e->direction == IN) { ep = e; break; }
    }
    if (!ep) {
        kprintf(0, "[xhci] слот %d: HID без interrupt IN\r\n", dev->address);
        return;
    }

    ud_hid_t *h = (ud_hid_t *)malloc(sizeof(*h));
    if (!h) return;
    memset(h, 0, sizeof(*h));
    h->dev = dev;
    h->ep = ep;
    h->iface_num = iface->num;
    h->led_sent = 0xFF;

    if (iface->sub == 1) {
        /* bootable: пробуем boot-протокол */
        int pr = ud_ctrl(dev,
                         gen_bmRequestType(host_to_device, class_type, iface_recp),
                         0x0B /* SET_PROTOCOL */, 0, (u16)iface->num, 0, NULL);
        kprintf(0, "[xhci] HID слот %d: SET_PROTOCOL(boot) -> %d\r\n", dev->address, pr);
        h->boot = 1;
        h->mouse = (iface->prot == 2);
        h->report_len = h->mouse ? 5 : 8;
        if (ep->maxpacketsize > h->report_len) h->report_len = ep->maxpacketsize;
    } else {
        int rlen = iface->hid_report_len;
        if (rlen <= 0 || rlen > 4096) rlen = 256;
        u8 *rdesc = (u8 *)malloc((size_t)rlen);
        if (!rdesc) { free(h); return; }
        int n = get_descriptor(dev,
                               gen_bmRequestType(device_to_host, class_type, iface_recp),
                               0x22, 0, rdesc, rlen);
        kprintf(0, "[xhci] HID слот %d: report descriptor -> %d байт (запрошено %d)\r\n",
                dev->address, n, rlen);
        if (n <= 0) {
            free(rdesc);
            /* fallback: boot-режим */
            h->boot = 1;
            h->mouse = (iface->prot == 2);
            h->report_len = h->mouse ? 3 : 8;
            if (ep->maxpacketsize > h->report_len) h->report_len = ep->maxpacketsize;
        } else {
            if (ud_hid_parse_report_desc(h, rdesc, n) != 0) {
                /* парсинг не удался - пробуем boot-протокол */
                kprintf(0, "[xhci] HID слот %d: парсинг report descriptor не удался, fallback в boot\r\n",
                        dev->address);
                free(rdesc);
                h->boot = 1;
                h->mouse = (iface->prot == 2);
                h->report_len = h->mouse ? 3 : 8;
                if (ep->maxpacketsize > h->report_len) h->report_len = ep->maxpacketsize;
                goto create_queue;
            }
            free(rdesc);
            kprintf(0, "[xhci] HID слот %d: generic, полей %d, отчёт %d байт\r\n",
                    dev->address, h->nfields, h->report_len);
            /* мышь, если есть оси X/Y */
            for (int i = 0; i < h->nfields; ++i) {
                ud_hid_field_t *f = &h->fields[i];
                for (int u = 0; u < f->count; ++u) {
                    uint16_t us = f->usages ? f->usages[u] : 0;
                    if (f->page == 0x01 && (us == 0x30 || us == 0x31)) h->mouse = 1;
                }
            }
            if (h->report_len < ep->maxpacketsize && ep->maxpacketsize <= 64)
                h->report_len = ep->maxpacketsize;
        }
    }

create_queue:
    int reqsize = h->report_len;
    if (reqsize < ep->maxpacketsize) reqsize = ep->maxpacketsize;
    if (reqsize < 8) reqsize = 8;
    if (reqsize > 4096) reqsize = 4096;
    h->queue = dev->controller->create_intr_queue(ep, reqsize, 4, 0);
    if (!h->queue) {
        kprintf(0, "[xhci] слот %d: intr-очередь HID не создана\r\n", dev->address);
        ud_hid_free_fields(h);
        free(h);
        return;
    }

    h->inout = inout_device_register(h->mouse ? INOUT_DEV_MOUSE : INOUT_DEV_KEYBOARD,
                                     h->mouse ? "USB Mouse" : "USB HID Keyboard", h);
    kprintf(0, "[xhci] HID слот %d: inout регистрация -> %s\r\n",
            dev->address, h->inout ? "OK" : "FAIL");
    if (h->inout) h->inout->set_leds = ud_hid_set_leds_cb;
    h->alive = 1;
    h->next = g_hids;
    g_hids = h;
    kprintf(0, "[xhci] HID слот %d: %s, %s, отчёт %d байт\r\n",
            dev->address, h->mouse ? "мышь" : "клавиатура",
            h->boot ? "boot" : "generic", h->report_len);
}

static void ud_hid_destroy_for(usbdev_t *dev) {
    ud_hid_t **pp = &g_hids;
    while (*pp) {
        ud_hid_t *h = *pp;
        if (h->dev == dev) {
            *pp = h->next;
            h->alive = 0;
            if (h->inout) {
                inout_device_unregister(h->inout);
                h->inout = NULL;
            }
            if (h->queue) {
                dev->controller->destroy_intr_queue(h->ep, h->queue);
                h->queue = NULL;
            }
            ud_hid_free_fields(h);
            free(h);
        } else {
            pp = &h->next;
        }
    }
}

/* --- HID: обработка отчётов --- */

static void ud_hid_emit_key(ud_hid_t *h, uint16_t usage, int down) {
    uint16_t code = ud_hid_keycode(usage);
    if (code) inout_push_event(h->inout, EV_KEY, code, down ? 1 : 0);
}

static void ud_hid_boot_keyboard(ud_hid_t *h, const u8 *r) {
    uint8_t mods = r[0];
    for (int i = 0; i < 8; ++i) {
        int now = (mods >> i) & 1;
        int was = (h->prev_mods >> i) & 1;
        if (now != was) ud_hid_emit_key(h, (uint16_t)(0xE0 + i), now);
    }
    h->prev_mods = mods;
    for (int i = 0; i < 6; ++i) {
        uint8_t u = r[2 + i];
        if (u < 4) continue;
        int seen = 0;
        for (int j = 0; j < 6; ++j)
            if (h->prev_keys[j] == u) seen = 1;
        if (!seen) ud_hid_emit_key(h, u, 1);
    }
    for (int j = 0; j < 6; ++j) {
        uint8_t u = h->prev_keys[j];
        if (u < 4) continue;
        int seen = 0;
        for (int i = 0; i < 6; ++i)
            if (r[2 + i] == u) seen = 1;
        if (!seen) ud_hid_emit_key(h, u, 0);
    }
    memcpy(h->prev_keys, r + 2, 6);
    inout_push_event(h->inout, EV_SYN, SYN_REPORT, 0);
}

static void ud_hid_boot_mouse(ud_hid_t *h, const u8 *r) {
    static const uint16_t btns[3] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
    uint8_t b = r[0] & 7;
    for (int i = 0; i < 3; ++i) {
        int now = (b >> i) & 1;
        int was = (h->prev_btns >> i) & 1;
        if (now != was) inout_push_event(h->inout, EV_KEY, btns[i], now ? 1 : 0);
    }
    h->prev_btns = b;
    int8_t x = (int8_t)r[1];
    int8_t y = (int8_t)r[2];
    int8_t w = (h->report_len >= 4) ? (int8_t)r[3] : 0;
    if (x) inout_push_event(h->inout, EV_REL, REL_X, x);
    if (y) inout_push_event(h->inout, EV_REL, REL_Y, y);
    if (w) inout_push_event(h->inout, EV_REL, REL_WHEEL, w);
    inout_push_event(h->inout, EV_SYN, SYN_REPORT, 0);
}

static void ud_hid_generic_report(ud_hid_t *h, const u8 *r) {
    const u8 *p = r;
    int id = 0;
    if (h->has_id) { id = r[0]; p = r + 1; }

    uint16_t now_usages[64];
    int nnow = 0;
    uint8_t btns = 0;
    int32_t relx = 0, rely = 0, wheel = 0;
    int hasx = 0, hasy = 0, hasw = 0;

    for (int i = 0; i < h->nfields; ++i) {
        ud_hid_field_t *f = &h->fields[i];
        if (h->has_id && f->report_id != id) continue;
        if (f->is_var) {
            for (int u = 0; u < f->count; ++u) {
                uint16_t us = f->usages ? f->usages[u] : 0;
                if (f->page == 0x07) {
                    int bit = ud_hid_getbits(p, f->bitofs + (uint32_t)u * f->size, f->size);
                    if (bit && us >= 4 && nnow < 64) now_usages[nnow++] = us;
                } else if (f->page == 0x09) {
                    int bit = ud_hid_getbits(p, f->bitofs + (uint32_t)u * f->size, f->size);
                    if (bit && us >= 1 && us <= 8) btns |= (uint8_t)(1u << (us - 1));
                } else if (f->page == 0x01) {
                    int32_t v = f->is_signed
                        ? ud_hid_getbits_signed(p, f->bitofs + (uint32_t)u * f->size, f->size)
                        : ud_hid_getbits(p, f->bitofs + (uint32_t)u * f->size, f->size);
                    if (us == 0x30) { relx += v; hasx = 1; }
                    else if (us == 0x31) { rely += v; hasy = 1; }
                    else if (us == 0x38) { wheel += v; hasw = 1; }
                }
            }
        } else {
            /* array: значения - сами usage (страница 7) */
            for (int u = 0; u < f->count; ++u) {
                int v = ud_hid_getbits(p, f->bitofs + (uint32_t)u * f->size, f->size);
                if (v >= 4 && f->page == 0x07 && nnow < 64)
                    now_usages[nnow++] = (uint16_t)v;
            }
        }
    }

    static const uint16_t btn_codes[5] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA };
    for (int i = 0; i < 5; ++i) {
        int now = (btns >> i) & 1;
        int was = (h->prev_btns >> i) & 1;
        if (now != was) inout_push_event(h->inout, EV_KEY, btn_codes[i], now ? 1 : 0);
    }
    h->prev_btns = btns;

    for (int i = 0; i < nnow; ++i) {
        int seen = 0;
        for (int j = 0; j < h->nprev; ++j)
            if (h->prev_usages[j] == now_usages[i]) seen = 1;
        if (!seen) ud_hid_emit_key(h, now_usages[i], 1);
    }
    for (int j = 0; j < h->nprev; ++j) {
        int seen = 0;
        for (int i = 0; i < nnow; ++i)
            if (now_usages[i] == h->prev_usages[j]) seen = 1;
        if (!seen) ud_hid_emit_key(h, h->prev_usages[j], 0);
    }
    memcpy(h->prev_usages, now_usages, (size_t)nnow * sizeof(uint16_t));
    h->nprev = nnow;

    if (hasx && relx) inout_push_event(h->inout, EV_REL, REL_X, relx);
    if (hasy && rely) inout_push_event(h->inout, EV_REL, REL_Y, rely);
    if (hasw && wheel) inout_push_event(h->inout, EV_REL, REL_WHEEL, wheel);
    inout_push_event(h->inout, EV_SYN, SYN_REPORT, 0);
}

static void ud_hid_poll(ud_hid_t *h) {
    if (!h->queue || !h->inout) return;
    u8 *data;
    while ((data = h->dev->controller->poll_intr_queue(h->queue)) != NULL) {
        if (!h->seen_report) {
            h->seen_report = 1;
            kprintf(0, "[xhci] HID слот %d: первый отчёт получен\r\n", h->dev->address);
        }
        u8 buf[256];
        int len = h->report_len;
        if (len > 256) len = 256;
        memcpy(buf, data, (size_t)len);
        if (h->boot) {
            if (h->mouse) ud_hid_boot_mouse(h, buf);
            else ud_hid_boot_keyboard(h, buf);
        } else {
            ud_hid_generic_report(h, buf);
        }
    }
}

static void ud_hid_leds_service(ud_hid_t *h) {
    if (!h->led_dirty) return;
    uint8_t leds = h->led_pending;
    uint8_t v = 0;
    if (leds & INOUT_MOD_NUMLOCK) v |= 0x01;
    if (leds & INOUT_MOD_CAPSLOCK) v |= 0x02;
    if (leds & INOUT_MOD_SCROLLLOCK) v |= 0x04;
    if (v == h->led_sent) { h->led_dirty = 0; return; }
    int r = ud_ctrl(h->dev,
                    gen_bmRequestType(host_to_device, class_type, iface_recp),
                    0x09 /* SET_REPORT */, (2 << 8), (u16)h->iface_num, 1, &v);
    if (r >= 0) h->led_sent = v;
    h->led_dirty = 0;
}

/* --- MSC (BOT + SCSI) --- */

typedef struct ud_msc {
    usbdev_t *dev;
    endpoint_t *ep_in, *ep_out;
    uint32_t tag;
    uint8_t lun;
    char model[48];
    uint32_t block_size;
    uint64_t blocks;
    disk_t *disk;
    volatile int mb_state;      /* 0 idle, 1 pending, 2 done */
    volatile int mb_write;
    uint64_t mb_lba;
    uint32_t mb_count;
    void *mb_buf;
    int mb_result;
    struct ud_msc *next;
} ud_msc_t;

static ud_msc_t *g_mscs;

static void ud_put32le(u8 *p, uint32_t v) {
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}
static uint32_t ud_get32le(const u8 *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}
static void ud_put32be(u8 *p, uint32_t v) {
    p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v;
}
static uint32_t ud_get32be(const u8 *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}
static uint64_t ud_get64be(const u8 *p) {
    return ((uint64_t)ud_get32be(p) << 32) | ud_get32be(p + 4);
}

static void ud_msc_clear_halt(ud_msc_t *m, endpoint_t *ep) {
    u16 addr = (u16)(ep->endpoint | ((ep->direction == IN) ? 0x80 : 0x00));
    ud_ctrl(m->dev,
            gen_bmRequestType(host_to_device, standard_type, endp_recp),
            CLEAR_FEATURE, ENDPOINT_HALT, addr, 0, NULL);
}

/* 0 ok, -2 check condition (CSW status != 0), -1 transport error */
static int ud_msc_bot(ud_msc_t *m, const u8 *cdb, int cdb_len, int dir_in,
                      void *data, uint32_t len) {
    hci_t *c = m->dev->controller;
    u8 cbw[31];
    memset(cbw, 0, sizeof(cbw));
    ud_put32le(cbw + 0, 0x43425355u);
    ud_put32le(cbw + 4, ++m->tag);
    ud_put32le(cbw + 8, len);
    cbw[12] = dir_in ? 0x80 : 0x00;
    cbw[13] = m->lun;
    cbw[14] = (u8)cdb_len;
    memcpy(cbw + 15, cdb, (size_t)cdb_len);

    int n = c->bulk(m->ep_out, 31, cbw, 1);
    if (n < 0) {
        kprintf(0, "[xhci] MSC слот %d: CBW bulk OUT ошибка %d (cdb[0]=0x%02x)\r\n",
                m->dev->address, n, cdb[0]);
        ud_msc_clear_halt(m, m->ep_out);
        return -1;
    }
    if (len) {
        endpoint_t *ep = dir_in ? m->ep_in : m->ep_out;
        n = c->bulk_timeout(ep, (int)len, (u8 *)data, USB_MAX_PROCESSING_TIME_US);
        if (n < 0) {
            kprintf(0, "[xhci] MSC слот %d: data bulk ошибка %d (cdb[0]=0x%02x,len=%u)\r\n",
                    m->dev->address, n, cdb[0], len);
            ud_msc_clear_halt(m, ep);
        }
    }
    u8 csw[13];
    memset(csw, 0, sizeof(csw));
    n = c->bulk(m->ep_in, 13, csw, 1);
    if (n < 13 || ud_get32le(csw + 0) != 0x53425355u) {
        kprintf(0, "[xhci] MSC слот %d: плохой CSW (n=%d, sig=0x%08x)\r\n",
                m->dev->address, n, ud_get32le(csw + 0));
        ud_msc_clear_halt(m, m->ep_in);
        return -1;
    }
    if (csw[12] != 0) return -2;
    return 0;
}

static void ud_msc_tur_sense(ud_msc_t *m) {
    u8 sense[18];
    u8 cdb[6] = { 0x03, 0, 0, 0, 18, 0 };
    memset(sense, 0, sizeof(sense));
    ud_msc_bot(m, cdb, 6, 1, sense, sizeof(sense));
}

static int ud_msc_cmd(ud_msc_t *m, const u8 *cdb, int cdb_len, int dir_in,
                      void *data, uint32_t len) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        int r = ud_msc_bot(m, cdb, cdb_len, dir_in, data, len);
        if (r == 0) return 0;
        if (r == -2) {
            ud_msc_tur_sense(m);
            u8 tur[6] = { 0x00, 0, 0, 0, 0, 0 };
            ud_msc_bot(m, tur, 6, 1, NULL, 0);
            continue;
        }
        return -1;
    }
    return -1;
}

static int ud_msc_rw_blocks(ud_msc_t *m, uint64_t lba, uint32_t count,
                            void *buf, int write) {
    uint32_t chunk = 65536u / (m->block_size ? m->block_size : 512);
    if (chunk == 0) chunk = 1;
    u8 *p = (u8 *)buf;
    while (count) {
        uint32_t n = count > chunk ? chunk : count;
        u8 cdb[10];
        memset(cdb, 0, sizeof(cdb));
        cdb[0] = write ? 0x2A : 0x28;
        ud_put32be(cdb + 2, (uint32_t)lba);
        cdb[7] = (u8)(n >> 8);
        cdb[8] = (u8)n;
        int r = ud_msc_cmd(m, cdb, 10, !write, p, n * m->block_size);
        if (r != 0) return -1;
        p += (size_t)n * m->block_size;
        lba += n;
        count -= n;
    }
    return 0;
}

static int ud_msc_disk_rw(disk_t *disk, uint64_t lba, uint32_t count,
                          void *buf, int write) {
    ud_msc_t *m = (ud_msc_t *)disk->priv;
    if (!m || !m->dev) return -1;
    if (count == 0) return 0;
    /* один запрос за раз: 0 -> занят полями (3) -> pending (1) -> done (2) */
    for (;;) {
        int prev = __sync_val_compare_and_swap((int *)&m->mb_state, 0, 3);
        if (prev == 0) break;
        if (prev == 2) __sync_lock_test_and_set((int *)&m->mb_state, 0);
        sched_sleep_ms(1);
    }
    m->mb_write = write;
    m->mb_lba = lba;
    m->mb_count = count;
    m->mb_buf = buf;
    __asm__ volatile("mfence" ::: "memory");
    m->mb_state = 1;   /* поток-владелец подхватит */
    while (m->mb_state == 1)
        sched_sleep_ms(1);
    int r = m->mb_result;
    __sync_lock_test_and_set((int *)&m->mb_state, 0);
    return r;
}

static int ud_msc_read_cb(disk_t *disk, uint64_t lba, uint32_t count, void *buf) {
    return ud_msc_disk_rw(disk, lba, count, buf, 0);
}
static int ud_msc_write_cb(disk_t *disk, uint64_t lba, uint32_t count, const void *buf) {
    return ud_msc_disk_rw(disk, lba, count, (void *)buf, 1);
}
static int ud_msc_flush_cb(disk_t *disk) {
    (void)disk;
    return 0;
}

static const disk_ops_t g_ud_msc_ops = {
    .read_blocks = ud_msc_read_cb,
    .write_blocks = ud_msc_write_cb,
    .flush = ud_msc_flush_cb,
};

static void ud_msc_service(ud_msc_t *m) {
    if (m->mb_state != 1) return;
    int r = ud_msc_rw_blocks(m, m->mb_lba, m->mb_count, m->mb_buf, m->mb_write);
    m->mb_result = r;
    __asm__ volatile("mfence" ::: "memory");
    m->mb_state = 2;
}

static void ud_msc_init_iface(usbdev_t *dev, ud_iface_t *iface) {
    endpoint_t *ep_in = NULL, *ep_out = NULL;
    for (int i = iface->ep_first; i < iface->ep_first + iface->ep_count; ++i) {
        if (i < 0 || i >= dev->num_endp) continue;
        endpoint_t *e = &dev->endpoints[i];
        if (e->type != BULK) continue;
        if (e->direction == IN && !ep_in) ep_in = e;
        if (e->direction == OUT && !ep_out) ep_out = e;
    }
    if (!ep_in || !ep_out) {
        kprintf(0, "[xhci] слот %d: MSC без bulk endpoints\r\n", dev->address);
        return;
    }

    ud_msc_t *m = (ud_msc_t *)malloc(sizeof(*m));
    if (!m) return;
    memset(m, 0, sizeof(*m));
    m->dev = dev;
    m->ep_in = ep_in;
    m->ep_out = ep_out;
    m->tag = 1;

    /* INQUIRY для имени модели */
    u8 inq[36];
    u8 cdb6[6] = { 0x12, 0, 0, 0, 36, 0 };
    memset(inq, 0, sizeof(inq));
    if (ud_msc_cmd(m, cdb6, 6, 1, inq, sizeof(inq)) == 0) {
        char tmp[32];
        int o = 0;
        for (int i = 8; i < 16 && inq[i]; ++i) tmp[o++] = (char)inq[i];
        tmp[o++] = ' ';
        for (int i = 16; i < 32 && inq[i]; ++i) tmp[o++] = (char)inq[i];
        while (o > 0 && tmp[o - 1] == ' ') --o;
        tmp[o] = 0;
        if (o > 0) {
            /* убрать двойные пробелы в начале вендора */
            int s = 0;
            while (tmp[s] == ' ') ++s;
            strncpy(m->model, tmp + s, sizeof(m->model) - 1);
        }
    }
    if (!m->model[0]) strncpy(m->model, "USB Mass Storage", sizeof(m->model) - 1);

    /* готовность: TUR с повторами */
    {
        int ok = 0;
        for (int t = 0; t < 10 && !ok; ++t) {
            u8 tur[6] = { 0x00, 0, 0, 0, 0, 0 };
            if (ud_msc_bot(m, tur, 6, 1, NULL, 0) == 0) ok = 1;
            else { ud_msc_tur_sense(m); sched_sleep_ms(100); }
        }
        if (!ok) {
            kprintf(0, "[xhci] слот %d: накопитель не готов\r\n", dev->address);
            free(m);
            return;
        }
    }

    /* READ CAPACITY */
    uint64_t blocks = 0;
    uint32_t bsize = 0;
    {
        u8 resp[8];
        u8 cdb[10];
        memset(cdb, 0, sizeof(cdb));
        memset(resp, 0, sizeof(resp));
        cdb[0] = 0x25;
        if (ud_msc_cmd(m, cdb, 10, 1, resp, sizeof(resp)) == 0) {
            blocks = (uint64_t)ud_get32be(resp) + 1;
            bsize = ud_get32be(resp + 4);
        }
    }
    if ((bsize != 512 && bsize != 1024 && bsize != 2048 && bsize != 4096) || !blocks) {
        u8 resp[32];
        u8 cdb[16];
        memset(cdb, 0, sizeof(cdb));
        memset(resp, 0, sizeof(resp));
        cdb[0] = 0x9E;
        cdb[1] = 0x10;
        cdb[13] = (u8)sizeof(resp);
        if (ud_msc_cmd(m, cdb, 16, 1, resp, sizeof(resp)) == 0) {
            blocks = ud_get64be(resp + 4) + 1;
            bsize = ud_get32be(resp + 12);
        }
    }
    if ((bsize != 512 && bsize != 1024 && bsize != 2048 && bsize != 4096) || !blocks) {
        kprintf(0, "[xhci] слот %d: READ CAPACITY не удалась\r\n", dev->address);
        free(m);
        return;
    }
    m->block_size = bsize;
    m->blocks = blocks;

    m->next = g_mscs;
    g_mscs = m;
    m->disk = disk_register(DISK_TYPE_USB, NULL, m->model, blocks, bsize,
                            &g_ud_msc_ops, m);
    kprintf(0, "[xhci] MSC слот %d: %s, блоков %llu по %u\r\n",
            dev->address, m->model, (unsigned long long)blocks, bsize);
}

static void ud_msc_destroy_for(usbdev_t *dev) {
    ud_msc_t **pp = &g_mscs;
    while (*pp) {
        ud_msc_t *m = *pp;
        if (m->dev == dev) {
            *pp = m->next;
            m->dev = NULL;
            if (m->disk) {
                disk_unregister(m->disk);
                m->disk = NULL;
            }
            /* если чужой поток ждёт mailbox - разбудить ошибкой.
               Структуру не освобождаем: поток мог только проснуться. */
            if (m->mb_state == 3) {
                for (int t = 0; t < 50 && m->mb_state == 3; ++t)
                    sched_sleep_ms(1);
            }
            if (m->mb_state == 1) {
                m->mb_result = -1;
                __asm__ volatile("mfence" ::: "memory");
                m->mb_state = 2;
            }
        } else {
            pp = &m->next;
        }
    }
}

/* --- уничтожение устройства (каскадно) --- */

static void ud_destroy_dev(usbdev_t *dev) {
    if (!dev || dev->address == 0) return;
    hci_t *c = dev->controller;

    ud_hub_t *hub = ud_hub_of(dev);
    if (hub) {
        for (int p = 0; p < hub->nports; ++p) {
            usbdev_t *ch = hub->children ? hub->children[p] : NULL;
            if (hub->children) hub->children[p] = NULL;
            if (ch) ud_destroy_dev(ch);
        }
        ud_hub_unlink(hub);
        free(hub->children);
        free(hub->fails);
        free(hub->next_try);
        free(hub);
    }

    ud_hid_destroy_for(dev);
    ud_msc_destroy_for(dev);

    if (c && c->destroy_device)
        c->destroy_device(c, dev->address);
    free(dev->configuration);
    dev->configuration = NULL;
    free(dev->descriptor);
    dev->descriptor = NULL;
    usb_detach_device(c, dev->address);
}

/* --- поток контроллеров --- */

#define UD_MAX_HC 4

static hci_t *g_ctrls[UD_MAX_HC];
static int g_nctrl;

static void xhci_thread(void *arg) {
    (void)arg;
    thread_t *cur = sched_get_current();
    if (cur) g_owner_tid = cur->tid;

    extern device_t drvs[DRV_DEVICES_MAX_COUNT];
    int n = 0;
    for (int i = 0; i < DRV_DEVICES_MAX_COUNT && n < UD_MAX_HC; ++i) {
        device_t *d = &drvs[i];
        if (d->bus != BUS_PCI) continue;
        if (!(d->class_code == 0x0C && d->subclass == 0x03 && d->prog_if == 0x30))
            continue;
        uint64_t bar = pci_bar_address(d, 0);
        if (!bar || (d->bars[0] & 1)) {
            kprintf(0, "[xhci] %02x:%02x.%x: непригодный BAR0\r\n",
                    d->bus_num, d->slot, d->func);
            continue;
        }
        kprintf(0, "[xhci] контроллер %02x:%02x.%x BAR0=0x%llx\r\n",
                d->bus_num, d->slot, d->func, (unsigned long long)bar);
        hci_t *c = xhci_init((unsigned long)bar);
        if (!c) {
            kprintf(0, "[xhci] контроллер %02x:%02x.%x: init не удался\r\n",
                    d->bus_num, d->slot, d->func);
            continue;
        }
        c->pcidev = ((uint32_t)d->bus_num << 16) | ((uint32_t)d->slot << 8) | d->func;
        g_ctrls[n++] = c;

        usbdev_t *rh = (c->devices && c->devices[0]) ? c->devices[0] : NULL;
        ud_root_t *rdata = rh ? (ud_root_t *)rh->data : NULL;
        int np = rdata ? rdata->nports : 0;
        if (rh) ud_hub_new(rh, np, 0, 1);
    }
    g_nctrl = n;
    kprintf(0, "[xhci] поток: контроллеров %d\r\n", n);
    if (n == 0) sched_thread_exit();

    uint64_t last_scan = 0;
    for (;;) {
        int worked = 0;

        for (ud_hid_t *h = g_hids; h; h = h->next) {
            ud_hid_poll(h);
            ud_hid_leds_service(h);
        }
        for (ud_msc_t *m = g_mscs; m; m = m->next) {
            if (m->mb_state == 1) {
                ud_msc_service(m);
                worked = 1;
            }
        }

        uint64_t now = ud_now_ms();
        if (now - last_scan >= 250) {
            last_scan = now;
            ud_hub_t *snap[32];
            int ns = 0;
            for (ud_hub_t *h = g_hubs; h && ns < 32; h = h->next)
                snap[ns++] = h;
            for (int i = 0; i < ns; ++i)
                ud_scan_hub(snap[i]);
        }

        if (!worked) sched_sleep_ms(1);
    }
}

/* ===================================================================== */
/*  Регистрация драйвера в drvm                                           */
/* ===================================================================== */

static int ud_xhci_probe(device_t *dev) {
    (void)dev;
    return 0;   /* вся работа - в потоке xhci_thread (длинные ожидания) */
}

static int ud_xhci_start(device_t *dev) {
    (void)dev;
    return 0;
}

static const struct driver_ops g_xhci_ops = {
    .probe = ud_xhci_probe,
    .start = ud_xhci_start,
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
