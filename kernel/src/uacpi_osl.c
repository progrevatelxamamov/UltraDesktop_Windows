#include <uacpi/kernel_api.h>
#include <uacpi/types.h>
#include <uacpi/platform/arch_helpers.h>
#include <limine.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <mm/malloc.h>
#include <stb.h>
#include <klog.h>
#include "kpcontrol.h"
#include <drv/drvf.h>
#include <io.h>
#include <services/irqservice.h>
#include <scheduler/scheduler.h>

typedef struct {
    uacpi_interrupt_handler handler;
    uacpi_handle            ctx;
} uacpi_irq_entry_t;

static uacpi_irq_entry_t g_uacpi_irq_slots[IRQSVC_MAX_IRQS];

static void uacpi_irq_dispatch(void *arg) {
    uacpi_irq_entry_t *e = (uacpi_irq_entry_t *)arg;
    if (e->handler)
        e->handler(e->ctx);
}

extern struct limine_rsdp_request dump_of_acpi_request;
extern struct limine_hhdm_request dump_of_hhdm_request;

/* ========================================================================= */
/* Трассировка вызовов OSL                                                   */
/* ========================================================================= */

static void osl_trace(const char *fn) {
    (void)fn;
}

#define OSL_TRACE() osl_trace(__func__)

/* ========================================================================= */
/* RSDP и MMIO                                                               */
/* ========================================================================= */

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out_rsdp_address) {
    OSL_TRACE();
    if (!dump_of_acpi_request.response ||
        !dump_of_acpi_request.response->address)
        return UACPI_STATUS_NOT_FOUND;

    uint64_t addr = (uint64_t)dump_of_acpi_request.response->address;
    uint64_t hhdm = pmm_get_hhdmoffset();

    if (hhdm && addr >= hhdm)
        addr -= hhdm;

    *out_rsdp_address = (uacpi_phys_addr)addr;
    return UACPI_STATUS_OK;
}

void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len) {
    OSL_TRACE();
    if (len == 0)
        return NULL;

    if (len > UINT64_MAX - addr) return NULL;
    return vmm_map_mmio(addr, len, PTE_PRESENT | PTE_WRITABLE | PTE_NX);
}

void uacpi_kernel_unmap(void *addr, uacpi_size len) {
    OSL_TRACE();
    (void)addr; (void)len;
}

/* ========================================================================= */
/* Память                                                                    */
/* ========================================================================= */

void *uacpi_kernel_alloc(uacpi_size size) {
    OSL_TRACE();
    return malloc(size);
}

void uacpi_kernel_free(void *mem) {
    OSL_TRACE();
    free(mem);
}

/* ========================================================================= */
/* Логирование                                                               */
/* ========================================================================= */

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *fmt, ...) {
    OSL_TRACE();
    (void)level;

    char src[512];
    va_list args;
    va_start(args, fmt);
    int len = stbsp_vsnprintf(src, sizeof(src), fmt, args);
    va_end(args);

    if (len < 0)
        return;
    if ((size_t)len >= sizeof(src))
        len = sizeof(src) - 1;

    char dst[sizeof(src) * 2];

    size_t j = 0;
    for (int i = 0; i < len; i++) {
        dst[j++] = src[i];
        if (src[i] == '\n')
            dst[j++] = '\r';
    }
    dst[j] = '\0';

    uint64_t adc = get_avalible_display_count();
    for (uint64_t i = 0; i < adc; i++)
        kprintf(i, "[uACPI] %s", dst);
}

/* ========================================================================= */
/* Время                                                                     */
/* ========================================================================= */

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) {
    OSL_TRACE();
    return (uacpi_u64)sched_get_time_ns();
}

void uacpi_kernel_stall(uacpi_u8 usec) {
    OSL_TRACE();
    uint64_t end = sched_get_time_ns() + ((uint64_t)usec * 1000ULL);
    while (sched_get_time_ns() < end) {
        __builtin_ia32_pause();
    }
}

void uacpi_kernel_sleep(uacpi_u64 msec) {
    OSL_TRACE();
    if (sched_get_current() != NULL) {
        sched_sleep_ms(msec);
    } else {
        uint64_t end = sched_get_time_ns() + (msec * 1000000ULL);
        while (sched_get_time_ns() < end) {
            __builtin_ia32_pause();
        }
    }
}

/* ========================================================================= */
/* Потоки                                                                    */
/* ========================================================================= */

uacpi_thread_id uacpi_kernel_get_thread_id(void) {
    OSL_TRACE();
    thread_t *cur = sched_get_current();
    return cur ? (uacpi_thread_id)cur->tid : (uacpi_thread_id)1;
}

/* ========================================================================= */
/* Спинлоки                                                                  */
/* ========================================================================= */

uacpi_handle uacpi_kernel_create_spinlock(void) {
    OSL_TRACE();
    kp_spinlock_t *sl = uacpi_kernel_alloc(sizeof(*sl));
    if (!sl) return NULL;
    sl->locked = 0;
    return (uacpi_handle)sl;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle) {
    OSL_TRACE();
    if (handle) uacpi_kernel_free(handle);
}

/* Запрет/восстановление всех прерываний на текущем CPU (cli/sti через RFLAGS).
 * uACPI вызывает их вокруг записи регистров перехода в сон (S5 / reboot). */
uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) {
    OSL_TRACE();
    return (uacpi_interrupt_state)kp_irq_save_disable();
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state) {
    OSL_TRACE();
    kp_irq_restore((uint64_t)state);
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle) {
    OSL_TRACE();
    kp_spinlock_t *sl = (kp_spinlock_t *)handle;

    uacpi_cpu_flags flags = (uacpi_cpu_flags)kp_irq_save_disable();
    while (__atomic_exchange_n(&sl->locked, 1, __ATOMIC_ACQUIRE))
        __builtin_ia32_pause();

    return flags;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags) {
    OSL_TRACE();
    kp_spinlock_t *sl = (kp_spinlock_t *)handle;
    __atomic_store_n(&sl->locked, 0, __ATOMIC_RELEASE);
    kp_irq_restore((uint64_t)flags);
}

/* ========================================================================= */
/* Семафоры                                                                  */
/* ========================================================================= */

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units) {
    OSL_TRACE();
    kp_semaphore_t *s = uacpi_kernel_alloc(sizeof(*s));
    if (!s) return NULL;
    s->count = (int32_t)initial_units;
    return (uacpi_handle)s;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle) {
    OSL_TRACE();
    if (handle) uacpi_kernel_free(handle);
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 timeout) {
    OSL_TRACE();
    kp_semaphore_t *s = (kp_semaphore_t *)handle;
    if (!s) return UACPI_STATUS_INVALID_ARGUMENT;

    if (kp_sem_wait(s, timeout))
        return UACPI_STATUS_OK;

    return UACPI_STATUS_TIMEOUT;
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle) {
    OSL_TRACE();
    kp_sem_signal((kp_semaphore_t *)handle);
}

/* ========================================================================= */
/* Мьютексы                                                                  */
/* ========================================================================= */

uacpi_handle uacpi_kernel_create_mutex(void) {
    OSL_TRACE();
    kp_mutex_t *m = uacpi_kernel_alloc(sizeof(*m));
    if (!m) return NULL;
    m->sem.count = 1;
    m->owner     = KP_MUTEX_UNLOCKED;
    m->recursion = 0;
    return (uacpi_handle)m;
}

void uacpi_kernel_free_mutex(uacpi_handle handle) {
    OSL_TRACE();
    if (handle) uacpi_kernel_free(handle);
}

uacpi_status uacpi_kernel_acquire_mutex(uacpi_handle handle, uacpi_u16 timeout) {
    OSL_TRACE();
    kp_mutex_t *m       = (kp_mutex_t *)handle;
    uacpi_thread_id tid = uacpi_kernel_get_thread_id();

    if (m->owner == (uint64_t)tid) {
        m->recursion++;
        return UACPI_STATUS_OK;
    }

    if (uacpi_kernel_wait_for_semaphore((uacpi_handle)&m->sem, timeout) != UACPI_STATUS_OK)
        return UACPI_STATUS_TIMEOUT;

    m->owner     = (uint64_t)tid;
    m->recursion = 1;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_release_mutex(uacpi_handle handle) {
    OSL_TRACE();
    kp_mutex_t *m       = (kp_mutex_t *)handle;
    uacpi_thread_id tid = uacpi_kernel_get_thread_id();

    if (m->owner != (uint64_t)tid)
        return;

    if (m->recursion > 1) {
        m->recursion--;
        return;
    }

    m->owner     = KP_MUTEX_UNLOCKED;
    m->recursion = 0;
    uacpi_kernel_signal_semaphore((uacpi_handle)&m->sem);
}

/* ========================================================================= */
/* Прерывания                                                                */
/* ========================================================================= */

uacpi_status uacpi_kernel_install_interrupt_handler(
    uacpi_u32 irq, uacpi_interrupt_handler handler, uacpi_handle ctx,
    uacpi_handle *out_irq_handle)
{
    OSL_TRACE();
    if (irq >= IRQSVC_MAX_IRQS)
        return UACPI_STATUS_INVALID_ARGUMENT;

    g_uacpi_irq_slots[irq].handler = handler;
    g_uacpi_irq_slots[irq].ctx     = ctx;

    if (irqservice_install_irq(irq, uacpi_irq_dispatch,
                              &g_uacpi_irq_slots[irq]) != 0)
        return UACPI_STATUS_INVALID_ARGUMENT;

    if (out_irq_handle)
        *out_irq_handle = (uacpi_handle)&g_uacpi_irq_slots[irq];

    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(
    uacpi_interrupt_handler handler, uacpi_handle irq_handle)
{
    OSL_TRACE();
    uacpi_irq_entry_t *e = (uacpi_irq_entry_t *)irq_handle;
    if (!e || e->handler != handler)
        return UACPI_STATUS_INVALID_ARGUMENT;

    uintptr_t irq = (uintptr_t)(e - g_uacpi_irq_slots);
    irqservice_uninstall_irq((uint32_t)irq);

    e->handler = NULL;
    e->ctx     = NULL;
    return UACPI_STATUS_OK;
}

/* ========================================================================= */
/* Work items                                                                */
/* ========================================================================= */

#define KP_WORK_QUEUE_SIZE 256

typedef struct {
    uacpi_work_type    type;
    uacpi_work_handler handler;
    uacpi_handle       ctx;
} kp_work_item_t;

static kp_work_item_t    g_work_queue[KP_WORK_QUEUE_SIZE];
static volatile uint32_t g_work_head    = 0;
static volatile uint32_t g_work_tail    = 0;
static volatile uint32_t g_work_pending = 0;
static volatile uint32_t g_work_busy    = 0;
static volatile uint32_t g_work_waiters = 0;

static kp_spinlock_t  g_work_lock;
static kp_semaphore_t g_work_wake_sem;
static kp_semaphore_t g_work_done_sem;

uacpi_handle uacpi_kernel_create_work_item(void) {
    OSL_TRACE();
    return (uacpi_handle)(uintptr_t)1;
}

void uacpi_kernel_free_work_item(uacpi_handle h) {
    OSL_TRACE();
    (void)h;
}

void uacpi_kernel_schedule_work(uacpi_work_type type,
                                uacpi_handle item,
                                uacpi_work_handler handler,
                                uacpi_handle ctx)
{
    OSL_TRACE();
    (void)item;
    if (!handler)
        return;

    uacpi_cpu_flags flags = uacpi_kernel_lock_spinlock(&g_work_lock);

    uint32_t next = (g_work_tail + 1) % KP_WORK_QUEUE_SIZE;
    if (next == g_work_head) {
        uacpi_kernel_unlock_spinlock(&g_work_lock, flags);
        uacpi_kernel_log(UACPI_LOG_ERROR,
                         "ACPI work queue overflow — dropping work\n");
        return;
    }

    g_work_queue[g_work_tail].type    = type;
    g_work_queue[g_work_tail].handler = handler;
    g_work_queue[g_work_tail].ctx     = ctx;
    __atomic_store_n(&g_work_tail, next, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_work_pending, 1, __ATOMIC_RELEASE);

    uacpi_kernel_unlock_spinlock(&g_work_lock, flags);

    uacpi_kernel_signal_semaphore((uacpi_handle)&g_work_wake_sem);
}

void kp_acpi_work_thread(void *arg) {
    (void)arg;

    for (;;) {
        uacpi_cpu_flags flags = uacpi_kernel_lock_spinlock(&g_work_lock);

        if (g_work_head == __atomic_load_n(&g_work_tail, __ATOMIC_ACQUIRE)) {
            uacpi_kernel_unlock_spinlock(&g_work_lock, flags);
            uacpi_kernel_wait_for_semaphore((uacpi_handle)&g_work_wake_sem, 0xFFFF);
            continue;
        }

        kp_work_item_t w = g_work_queue[g_work_head];
        __atomic_store_n(&g_work_head,
                         (g_work_head + 1) % KP_WORK_QUEUE_SIZE,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&g_work_busy, 1, __ATOMIC_RELEASE);

        uacpi_kernel_unlock_spinlock(&g_work_lock, flags);

        w.handler(w.ctx);

        flags = uacpi_kernel_lock_spinlock(&g_work_lock);
        __atomic_store_n(&g_work_busy, 0, __ATOMIC_RELEASE);
        uint32_t left    = __atomic_sub_fetch(&g_work_pending, 1,
                                              __ATOMIC_ACQ_REL);
        uint32_t waiters = __atomic_load_n(&g_work_waiters, __ATOMIC_ACQUIRE);
        uacpi_kernel_unlock_spinlock(&g_work_lock, flags);

        if (left == 0) {
            for (uint32_t i = 0; i < waiters; i++)
                uacpi_kernel_signal_semaphore((uacpi_handle)&g_work_done_sem);
        }
    }
}

uacpi_status uacpi_kernel_wait_for_work_completion(void) {
    OSL_TRACE();
    for (;;) {
        uacpi_cpu_flags flags = uacpi_kernel_lock_spinlock(&g_work_lock);
        uint32_t pending = __atomic_load_n(&g_work_pending, __ATOMIC_ACQUIRE);
        uint32_t busy    = __atomic_load_n(&g_work_busy, __ATOMIC_ACQUIRE);

        if (pending == 0 && busy == 0) {
            uacpi_kernel_unlock_spinlock(&g_work_lock, flags);
            return UACPI_STATUS_OK;
        }

        __atomic_fetch_add(&g_work_waiters, 1, __ATOMIC_ACQ_REL);
        uacpi_kernel_unlock_spinlock(&g_work_lock, flags);

        uacpi_kernel_wait_for_semaphore((uacpi_handle)&g_work_done_sem, 0xFFFF);

        __atomic_fetch_sub(&g_work_waiters, 1, __ATOMIC_ACQ_REL);
    }
}

/* ========================================================================= */
/* Firmware request                                                          */
/* ========================================================================= */

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *req) {
    OSL_TRACE();
    switch (req->type) {
    case UACPI_FIRMWARE_REQUEST_TYPE_BREAKPOINT:
        break;

    case UACPI_FIRMWARE_REQUEST_TYPE_FATAL:
        kprintf(0, "[uACPI] FATAL FIRMWARE ERROR: type=%u code=%u arg=0x%llx\n",
                req->fatal.type, req->fatal.code, req->fatal.arg);
        klog_loginfo("ACPI Fatal!\n\r");
        for (;;) {
            __asm__ volatile("cli; hlt");
        }

    default:
        kprintf(0, "[uACPI] Unknown firmware request type: %u\n", req->type);
        break;
    }

    return UACPI_STATUS_OK;
}

/* ========================================================================= */
/* PCI config space                                                          */
/* ========================================================================= */

static inline void kp_pci_cfg_write8(uint8_t bus, uint8_t slot, uint8_t func,
                                    uint8_t off, uint8_t val) {
    uint32_t aligned = off & ~3u;
    unsigned shift   = (off & 3u) * 8u;
    uint32_t old     = pci_cfg_read32(bus, slot, func, (uint8_t)aligned);
    uint32_t neu     = (old & ~(0xFFu << shift)) | ((uint32_t)val << shift);
    pci_cfg_write32(bus, slot, func, (uint8_t)aligned, neu);
}

static inline void kp_pci_cfg_write16(uint8_t bus, uint8_t slot, uint8_t func,
                                     uint8_t off, uint16_t val) {
    uint32_t aligned = off & ~3u;
    unsigned shift   = (off & 3u) * 8u;
    uint32_t old     = pci_cfg_read32(bus, slot, func, (uint8_t)aligned);
    uint32_t neu     = (old & ~(0xFFFFu << shift)) | ((uint32_t)val << shift);
    pci_cfg_write32(bus, slot, func, (uint8_t)aligned, neu);
}

typedef struct {
    uacpi_u16 segment;
    uacpi_u8  bus;
    uacpi_u8  slot;
    uacpi_u8  function;
} kp_pci_handle_t;

uacpi_status uacpi_kernel_pci_device_open(
    uacpi_pci_address address, uacpi_handle *out_handle)
{
    OSL_TRACE();
    if (!out_handle)
        return UACPI_STATUS_INVALID_ARGUMENT;

    kp_pci_handle_t *h = uacpi_kernel_alloc(sizeof(*h));
    if (!h)
        return UACPI_STATUS_OUT_OF_MEMORY;

    h->segment  = address.segment;
    h->bus      = address.bus;
    h->slot     = address.device;
    h->function = address.function;

    *out_handle = (uacpi_handle)h;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle) {
    OSL_TRACE();
    if (handle)
        uacpi_kernel_free(handle);
}

uacpi_status uacpi_kernel_pci_read8(
    uacpi_handle device, uacpi_size offset, uacpi_u8 *value)
{
    OSL_TRACE();
    if (!device || !value || offset > 0xFF)
        return UACPI_STATUS_INVALID_ARGUMENT;
    kp_pci_handle_t *h = (kp_pci_handle_t *)device;
    *value = pci_cfg_read8(h->bus, h->slot, h->function, (uint8_t)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read16(
    uacpi_handle device, uacpi_size offset, uacpi_u16 *value)
{
    OSL_TRACE();
    if (!device || !value || offset > 0xFF || (offset & 1))
        return UACPI_STATUS_INVALID_ARGUMENT;
    kp_pci_handle_t *h = (kp_pci_handle_t *)device;
    *value = pci_cfg_read16(h->bus, h->slot, h->function, (uint8_t)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read32(
    uacpi_handle device, uacpi_size offset, uacpi_u32 *value)
{
    OSL_TRACE();
    if (!device || !value || offset > 0xFF || (offset & 3))
        return UACPI_STATUS_INVALID_ARGUMENT;
    kp_pci_handle_t *h = (kp_pci_handle_t *)device;
    *value = pci_cfg_read32(h->bus, h->slot, h->function, (uint8_t)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write8(
    uacpi_handle device, uacpi_size offset, uacpi_u8 value)
{
    OSL_TRACE();
    if (!device || offset > 0xFF)
        return UACPI_STATUS_INVALID_ARGUMENT;
    kp_pci_handle_t *h = (kp_pci_handle_t *)device;
    kp_pci_cfg_write8(h->bus, h->slot, h->function, (uint8_t)offset, value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write16(
    uacpi_handle device, uacpi_size offset, uacpi_u16 value)
{
    OSL_TRACE();
    if (!device || offset > 0xFF || (offset & 1))
        return UACPI_STATUS_INVALID_ARGUMENT;
    kp_pci_handle_t *h = (kp_pci_handle_t *)device;
    kp_pci_cfg_write16(h->bus, h->slot, h->function, (uint8_t)offset, value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write32(
    uacpi_handle device, uacpi_size offset, uacpi_u32 value)
{
    OSL_TRACE();
    if (!device || offset > 0xFF || (offset & 3))
        return UACPI_STATUS_INVALID_ARGUMENT;
    kp_pci_handle_t *h = (kp_pci_handle_t *)device;
    pci_cfg_write32(h->bus, h->slot, h->function, (uint8_t)offset, value);
    return UACPI_STATUS_OK;
}

/* ========================================================================= */
/* Port I/O                                                                  */
/* ========================================================================= */

uacpi_status uacpi_kernel_io_map(
    uacpi_io_addr base, uacpi_size len, uacpi_handle *out_handle)
{
    OSL_TRACE();
    (void)len;
    if (!out_handle || base > 0xFFFF)
        return UACPI_STATUS_INVALID_ARGUMENT;
    *out_handle = (uacpi_handle)(uintptr_t)(base + 1);
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle) {
    OSL_TRACE();
    (void)handle;
}

static inline uacpi_status kp_io_port(uacpi_handle h, uacpi_size off,
                                      uint16_t *out_port)
{
    if (!h)
        return UACPI_STATUS_INVALID_ARGUMENT;
    uacpi_u64 port = (uintptr_t)h - 1 + off;
    if (port > 0xFFFF)
        return UACPI_STATUS_INVALID_ARGUMENT;
    *out_port = (uint16_t)port;
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read8(
    uacpi_handle handle, uacpi_size offset, uacpi_u8 *out_value)
{
    OSL_TRACE();
    if (!out_value) return UACPI_STATUS_INVALID_ARGUMENT;
    uint16_t port;
    uacpi_status st = kp_io_port(handle, offset, &port);
    if (uacpi_unlikely_error(st)) return st;
    *out_value = inb(port);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read16(
    uacpi_handle handle, uacpi_size offset, uacpi_u16 *out_value)
{
    OSL_TRACE();
    if (!out_value) return UACPI_STATUS_INVALID_ARGUMENT;
    uint16_t port;
    uacpi_status st = kp_io_port(handle, offset, &port);
    if (uacpi_unlikely_error(st)) return st;
    *out_value = inw(port);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read32(
    uacpi_handle handle, uacpi_size offset, uacpi_u32 *out_value)
{
    OSL_TRACE();
    if (!out_value) return UACPI_STATUS_INVALID_ARGUMENT;
    uint16_t port;
    uacpi_status st = kp_io_port(handle, offset, &port);
    if (uacpi_unlikely_error(st)) return st;
    *out_value = inl(port);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write8(
    uacpi_handle handle, uacpi_size offset, uacpi_u8 in_value)
{
    OSL_TRACE();
    uint16_t port;
    uacpi_status st = kp_io_port(handle, offset, &port);
    if (uacpi_unlikely_error(st)) return st;
    outb(port, in_value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write16(
    uacpi_handle handle, uacpi_size offset, uacpi_u16 in_value)
{
    OSL_TRACE();
    uint16_t port;
    uacpi_status st = kp_io_port(handle, offset, &port);
    if (uacpi_unlikely_error(st)) return st;
    outw(port, in_value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write32(
    uacpi_handle handle, uacpi_size offset, uacpi_u32 in_value)
{
    OSL_TRACE();
    uint16_t port;
    uacpi_status st = kp_io_port(handle, offset, &port);
    if (uacpi_unlikely_error(st)) return st;
    outl(port, in_value);
    return UACPI_STATUS_OK;
}