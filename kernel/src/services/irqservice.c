#include <services/irqservice.h>
#include <drv/drivers/ps2.h>
#include <cpu/pic.h>
#include <cpu/timers/pit.h>
#include <services/hal_apic.h>
#include <klog.h>
#include <io.h>
#include <memory.h>
#include <stddef.h>

/* -------------------------------------------------------------------------- */
/* Состояние                                                                  */
/* -------------------------------------------------------------------------- */

typedef struct {
    irqservice_handler_t handler;
    void                *ctx;
    bool                 installed;
} irq_slot_t;

static irq_slot_t              g_slots[IRQSVC_MAX_IRQS];
static irqservice_backend_t    g_backend   = IRQSVC_BACKEND_NONE;
static uint32_t                g_timer_hz  = 0;
static uint64_t                g_tick_count = 0;
static irqservice_tick_fn_t    g_tick_cb   = NULL;

/* -------------------------------------------------------------------------- */
/* Backend impls                                                              */
/* -------------------------------------------------------------------------- */

static int pic_backend_init(uint32_t hz) {
    pic_init();               /* ICW1-4, векторы 32..47 */
    pit_init(hz);             /* IRQ0, channel 0 */
    klog_loginfo("[IRQSVC] backend: PIC+PIT, hz=%u\n\r", hz);
    return 0;
}

static int apic_backend_init(uint32_t hz) {
    /* hal_apic_init внутри: parse MADT -> map LAPIC/IOAPIC ->
     * pic_disable -> lapic_init_bsp (калибровка по PIT) -> pit_disable. */
    hal_apic_init(hz);
    klog_loginfo("[IRQSVC] backend: IOAPIC+LAPIC, hz=%u\n\r", hz);
    return 0;
}

static void pic_backend_shutdown(void) {
    pic_set_mask(0xFFFF);     /* все линии замаскированы */
    /* PIT не выключаем: может понадобиться для калибровки LAPIC при switch. */
}

static void apic_backend_shutdown(void) {
    for (uint32_t i = 0; i < IRQSVC_APIC_GSIS; i++)
        hal_ioapic_disable_irq(i);

    /* Останавливаем LAPIC timer */
    hal_lapic_write_reg(LAPIC_LVT_TMR, LAPIC_TMR_M);
    hal_lapic_write_reg(LAPIC_ICR_TIMER, 0);
}

/* -------------------------------------------------------------------------- */
/* Init / shutdown                                                            */
/* -------------------------------------------------------------------------- */

int irqservice_init(irqservice_backend_t backend, uint32_t timer_hz) {
    if (g_backend != IRQSVC_BACKEND_NONE) {
        klog_loginfo("[IRQSVC] init: already initialized (backend=%d)\n\r",
                     (int)g_backend);
        return -1;
    }
    if (backend == IRQSVC_BACKEND_NONE)
        return -1;

    if (timer_hz == 0) timer_hz = 1000;
    g_timer_hz  = timer_hz;
    g_tick_count = 0;
    memset(g_slots, 0, sizeof(g_slots));

    int rc;
    switch (backend) {
    case IRQSVC_BACKEND_PIC_PIT: rc = pic_backend_init(timer_hz);  break;
    case IRQSVC_BACKEND_APIC:    rc = apic_backend_init(timer_hz); break;
    default: return -1;
    }

    if (rc == 0)
        g_backend = backend;
    return rc;
}

void irqservice_shutdown(void) {
    if (g_backend == IRQSVC_BACKEND_NONE) return;

    switch (g_backend) {
    case IRQSVC_BACKEND_PIC_PIT: pic_backend_shutdown();  break;
    case IRQSVC_BACKEND_APIC:    apic_backend_shutdown(); break;
    default: break;
    }

    g_backend    = IRQSVC_BACKEND_NONE;
    g_tick_cb    = NULL;
    g_tick_count = 0;
    memset(g_slots, 0, sizeof(g_slots));
}

int irqservice_switch(irqservice_backend_t backend, uint32_t timer_hz) {
    if (g_backend != IRQSVC_BACKEND_NONE) {
        /* Тихий shutdown без остановки PIT (нужен для калибровки LAPIC) */
        if (g_backend == IRQSVC_BACKEND_PIC_PIT)
            pic_backend_shutdown();
        else if (g_backend == IRQSVC_BACKEND_APIC)
            apic_backend_shutdown();

        g_backend = IRQSVC_BACKEND_NONE;
        memset(g_slots, 0, sizeof(g_slots));
    }
    return irqservice_init(backend, timer_hz);
}

irqservice_backend_t irqservice_get_backend(void) { return g_backend; }
uint32_t irqservice_get_timer_hz(void) { return g_timer_hz; }

/* -------------------------------------------------------------------------- */
/* IRQ install / uninstall                                                    */
/* -------------------------------------------------------------------------- */

int irqservice_enable_irq(uint32_t irq) {
    if (irq >= IRQSVC_MAX_IRQS)
        return -1;

    if (g_backend == IRQSVC_BACKEND_PIC_PIT) {
        if (irq >= IRQSVC_PIC_IRQS) return -1;
        if (irq == 2) return -1;  /* cascade — зарезервировано */

        if (irq >= 8) pic_unmask(2);   /* slave cascade */
        pic_unmask((uint8_t)irq);
        return 0;
    }

    if (g_backend == IRQSVC_BACKEND_APIC) {
        if (irq >= IRQSVC_APIC_GSIS) return -1;

        uint8_t vec  = (uint8_t)(IRQSVC_VECTOR_BASE + irq);
        uint8_t dest = (uint8_t)(g_lapic_bsp ? g_lapic_bsp->id : 0);

        hal_ioapic_route_gsi(irq, vec, dest);
        hal_ioapic_enable_irq(irq);
        return 0;
    }

    return -1;
}

int irqservice_install_irq(uint32_t irq,
                           irqservice_handler_t handler, void *ctx)
{
    if (irq >= IRQSVC_MAX_IRQS || !handler)
        return -1;

    if (g_backend == IRQSVC_BACKEND_PIC_PIT) {
        if (irq >= IRQSVC_PIC_IRQS) return -1;
        if (irq == 2) return -1;  /* cascade — зарезервировано */

        g_slots[irq].handler   = handler;
        g_slots[irq].ctx       = ctx;
        g_slots[irq].installed = true;

        if (irq >= 8) pic_unmask(2);   /* slave cascade */
        pic_unmask((uint8_t)irq);
        return 0;
    }

    if (g_backend == IRQSVC_BACKEND_APIC) {
        if (irq >= IRQSVC_APIC_GSIS) return -1;

        g_slots[irq].handler   = handler;
        g_slots[irq].ctx       = ctx;
        g_slots[irq].installed = true;

        uint8_t vec  = (uint8_t)(IRQSVC_VECTOR_BASE + irq);
        uint8_t dest = (uint8_t)(g_lapic_bsp ? g_lapic_bsp->id : 0);

        hal_ioapic_route_gsi(irq, vec, dest);
        hal_ioapic_enable_irq(irq);
        return 0;
    }

    return -1;
}

int irqservice_disable_irq(uint32_t irq) {
    if (irq >= IRQSVC_MAX_IRQS)
        return -1;

    if (g_backend == IRQSVC_BACKEND_PIC_PIT) {
        if (irq < IRQSVC_PIC_IRQS)
            pic_mask((uint8_t)irq);
        return 0;
    }
    if (g_backend == IRQSVC_BACKEND_APIC) {
        hal_ioapic_disable_irq(irq);
        return 0;
    }
    return -1;
}

int irqservice_uninstall_irq(uint32_t irq) {
    if (irq >= IRQSVC_MAX_IRQS || !g_slots[irq].installed)
        return -1;

    g_slots[irq].handler   = NULL;
    g_slots[irq].ctx       = NULL;
    g_slots[irq].installed = false;

    if (g_backend == IRQSVC_BACKEND_PIC_PIT) {
        if (irq < IRQSVC_PIC_IRQS)
            pic_mask((uint8_t)irq);
        return 0;
    }
    if (g_backend == IRQSVC_BACKEND_APIC) {
        hal_ioapic_disable_irq(irq);
        return 0;
    }
    return -1;
}

/* -------------------------------------------------------------------------- */
/* Tick                                                                       */
/* -------------------------------------------------------------------------- */

void irqservice_set_tick_callback(irqservice_tick_fn_t fn) {
    g_tick_cb = fn;
}

static void irqservice_on_tick(struct interrupt_frame *f) {
    g_tick_count++;
    if (g_tick_cb)
        g_tick_cb(f);
}

/* -------------------------------------------------------------------------- */
/* Dispatch                                                                   */
/* -------------------------------------------------------------------------- */

void irqservice_dispatch(struct interrupt_frame *f) {
    uint8_t vec = (uint8_t)f->vector;

    /* --- backend NONE: во время transition или после shutdown --- */
    if (g_backend == IRQSVC_BACKEND_NONE) {
        /* Тихо EOI, чтобы не залипнуть контроллер. */
        if (vec == APIC_SPURIOUS_VECTOR) return;
        if (vec == LAPIC_TIMER_VECTOR)   { hal_lapic_eoi(); return; }
        if (vec >= 32 && vec < 48)       { pic_eoi(vec - 32); return; }
        return;
    }

    uint8_t irq = (uint8_t)(vec - IRQSVC_VECTOR_BASE);

    /* --- PIC + PIT --- */
    if (g_backend == IRQSVC_BACKEND_PIC_PIT) {
        if (vec < IRQSVC_VECTOR_BASE || vec >= IRQSVC_VECTOR_BASE + 16)
            return;

        if (pic_is_spurious(irq)) {
            /* Spurious IRQ15 — EOI только master (через pic_eoi(0)). */
            if (irq == 15) pic_eoi(0);
            return;
        }

        if (irq == 0)
            irqservice_on_tick(f);
        
        if (irq == 1)
            ps2_irq_handler();
        
        if (irq == 12)
            ps2_irq_handler();

        if (g_slots[irq].installed)
            g_slots[irq].handler(g_slots[irq].ctx);

        pic_eoi(irq);
        return;
    }

    /* --- IOAPIC + LAPIC --- */
    if (g_backend == IRQSVC_BACKEND_APIC) {
        if (vec == APIC_SPURIOUS_VECTOR)
            return;  /* без EOI */

        if (vec == LAPIC_TIMER_VECTOR) {
            irqservice_on_tick(f);
            hal_lapic_eoi();
            return;
        }

        if (irq == 1) {
            ps2_irq_handler();
            hal_lapic_eoi();
        }

        if (irq == 12) {
            ps2_irq_handler();
            hal_lapic_eoi();
        }

        if (vec >= IRQSVC_VECTOR_BASE &&
            vec <  IRQSVC_VECTOR_BASE + IRQSVC_APIC_GSIS)
        {
            uint32_t gsi = (uint32_t)(vec - IRQSVC_VECTOR_BASE);
            if (g_slots[gsi].installed)
                g_slots[gsi].handler(g_slots[gsi].ctx);
            hal_lapic_eoi();
        }
        return;
    }
}

/* -------------------------------------------------------------------------- */
/* Time                                                                       */
/* -------------------------------------------------------------------------- */

uint64_t irqservice_get_ticks(void) {
    return g_tick_count;
}

uint64_t irqservice_get_time_ns(void) {
    if (g_timer_hz == 0) return 0;
    return (g_tick_count * 1000000000ULL) / (uint64_t)g_timer_hz;
}