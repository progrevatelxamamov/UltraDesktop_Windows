#ifndef IRQSERVICE_H
#define IRQSERVICE_H

#include <stdint.h>
#include <stdbool.h>
#include <cpu/idt.h>

typedef enum {
    IRQSVC_BACKEND_NONE    = 0,
    IRQSVC_BACKEND_PIC_PIT = 1,   /* legacy 8259A + 8253/8254 */
    IRQSVC_BACKEND_APIC    = 2,   /* IOAPIC + LAPIC timer     */
} irqservice_backend_t;

/* Пользовательский обработчик прерывания. */
typedef void (*irqservice_handler_t)(void *ctx);

/* Колбэк, вызываемый на каждый тик таймера. */
typedef void (*irqservice_tick_fn_t)(struct interrupt_frame *frame);

#define IRQSVC_MAX_IRQS    256
#define IRQSVC_PIC_IRQS     16
#define IRQSVC_APIC_GSIS   192   /* GSI 0..191 -> векторы 32..223 */
#define IRQSVC_VECTOR_BASE  32

/* -------------------------------------------------------------------------- */
/* Backend management                                                         */
/* -------------------------------------------------------------------------- */

/* Инициализирует backend. Если уже инициализирован — возвращает -1. */
int  irqservice_init(irqservice_backend_t backend, uint32_t timer_hz);

/* Атомарно переключает backend: shutdown текущего + init нового. */
int  irqservice_switch(irqservice_backend_t backend, uint32_t timer_hz);

/* Останавливает текущий backend. */
void irqservice_shutdown(void);

irqservice_backend_t irqservice_get_backend(void);
uint32_t             irqservice_get_timer_hz(void);

/* -------------------------------------------------------------------------- */
/* IRQ handlers                                                               */
/* -------------------------------------------------------------------------- */

int  irqservice_install_irq(uint32_t irq, irqservice_handler_t handler, void *ctx);
int  irqservice_uninstall_irq(uint32_t irq);

int irqservice_disable_irq(uint32_t irq);
int irqservice_enable_irq(uint32_t irq);

/* -------------------------------------------------------------------------- */
/* Dispatch                                                                   */
/* -------------------------------------------------------------------------- */

/* Вызывается из IDT stub'а для любого вектора >= 32. */
void irqservice_dispatch(struct interrupt_frame *frame);

/* Колбэк таймера (например, sched_tick). */
void irqservice_set_tick_callback(irqservice_tick_fn_t fn);

/* -------------------------------------------------------------------------- */
/* Time                                                                       */
/* -------------------------------------------------------------------------- */

uint64_t irqservice_get_ticks(void);
uint64_t irqservice_get_time_ns(void);

#endif /* IRQSERVICE_H */