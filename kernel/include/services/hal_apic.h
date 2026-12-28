#ifndef HAL_APIC_H
#define HAL_APIC_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ========================================================================= */
/* LAPIC registers                                                           */
/* ========================================================================= */

#define LAPIC_ID        0x020
#define LAPIC_ID_SHIFT  24

#define LAPIC_VERS      0x030
#define LAPIC_TPR       0x080
#define LAPIC_APRI      0x090
#define LAPIC_PPRI      0x0a0
#define LAPIC_EOI       0x0b0
#define LAPIC_RRR       0x0c0
#define LAPIC_LDR       0x0d0
#define LAPIC_DFR       0x0e0
#define LAPIC_SVR       0x0f0
# define LAPIC_SVR_ENABLE  0x00000100
# define LAPIC_SVR_FOCUS   0x00000200
# define LAPIC_SVR_EOI_BC_DIS 0x00001000

#define LAPIC_ISR       0x100
#define LAPIC_TMR       0x180
#define LAPIC_IRR       0x200
#define LAPIC_ESR       0x280

#define LAPIC_LVT_CMCI  0x2f0

#define LAPIC_ICRLO     0x300
# define LAPIC_DLMODE_FIXED   0x00000000
# define LAPIC_DLMODE_LOW     0x00000100
# define LAPIC_DLMODE_SMI     0x00000200
# define LAPIC_DLMODE_NMI     0x00000400
# define LAPIC_DLMODE_INIT    0x00000500
# define LAPIC_DLMODE_STARTUP 0x00000600
# define LAPIC_DLMODE_EXTINT  0x00000700

# define LAPIC_DSTMODE_PHYS   0x00000000
# define LAPIC_DSTMODE_LOG    0x00000800
# define LAPIC_DLSTAT_BUSY    0x00001000
# define LAPIC_LEVEL_ASSERT   0x00004000
# define LAPIC_LEVEL_DEASSERT 0x00000000
# define LAPIC_TRIGGER_EDGE   0x00000000
# define LAPIC_TRIGGER_LEVEL  0x00008000
# define LAPIC_DEST_DEFAULT   0x00000000
# define LAPIC_DEST_SELF      0x00040000
# define LAPIC_DEST_ALLINCL   0x00080000
# define LAPIC_DEST_ALLEXCL   0x000c0000

#define LAPIC_ICRHI     0x310

#define LAPIC_LVT_TMR   0x320
# define LAPIC_TMR_M    0x00010000
# define LAPIC_TMR_TM   0x00020000

#define LAPIC_LVT_THM   0x330
# define LAPIC_THM_M    0x00010000

#define LAPIC_LVT_PMC   0x340
# define LAPIC_PMC_M    0x00010000

#define LAPIC_LVT_LINT0 0x350
#define LAPIC_LVT_LINT1 0x360
# define LAPIC_LINT_M   0x00010000

#define LAPIC_LVT_ERR   0x370
# define LAPIC_ERR_M    0x00010000

#define LAPIC_ICR_TIMER 0x380
#define LAPIC_CCR_TIMER 0x390

#define LAPIC_DCR_TIMER 0x3e0
# define LAPIC_DCRT_DIV1 0x0b

/* ========================================================================= */
/* IOAPIC                                                                    */
/* ========================================================================= */

#define IOAPIC_IOREGSEL 0x00
#define IOAPIC_IOWIN    0x10

#define IOAPIC_ID       0x00
#define IOAPIC_VER      0x01
#define IOAPIC_ARB      0x02
#define IOAPIC_REDTBL   0x10

#define IOAPIC_DEL_FIXED 0x000
#define IOAPIC_DEL_LOPRI 0x100
#define IOAPIC_DEL_SMI   0x200
#define IOAPIC_DEL_NMI   0x400
#define IOAPIC_DEL_INIT  0x500
#define IOAPIC_DEL_EXTINT 0x700

#define IOAPIC_DEM_PHYS  0x000
#define IOAPIC_DEM_LOGIC 0x800

#define IOAPIC_POL_LOW    (1u << 13)
#define IOAPIC_TRIG_LEVEL (1u << 15)
#define IOAPIC_MSK        (1u << 16)
#define IOAPIC_DES_SHIFT  56

/* ========================================================================= */
/* IRQ numbers                                                               */
/* ========================================================================= */

#define IRQ_TIMER    0
#define IRQ_KEYBOARD 1
#define IRQ_COM2     3
#define IRQ_COM1     4
#define IRQ_FLOPPY   6
#define IRQ_ATA0     14
#define IRQ_ATA1     15

/* Векторы IDT для IOAPIC/ISA IRQ: 32 + irq. LAPIC timer — отдельный. */
#define APIC_IRQ_VECTOR_BASE 32
#define LAPIC_TIMER_VECTOR   32   /* 64, не конфликтует с PIC/PIT */
#define APIC_SPURIOUS_VECTOR 0xFF

/* ========================================================================= */
/* Per-CPU LAPIC                                                             */
/* ========================================================================= */

#define MAX_CPUS 256

typedef struct hal_lapic {
    uint32_t id;              /* APIC ID */
    uint32_t index;           /* индекс в массиве */
    bool     bsp;             /* true для bootstrap CPU */
    bool     enabled;         /* из MADT: enabled */
    bool     online_capable;  /* из MADT: online capable */
    bool     online;          /* true после init_bsp/init_ap */

    uint32_t timer_initial;   /* начальное значение LAPIC timer */
    uint32_t timer_hz;        /* частота тиков */
} hal_lapic_t;

extern hal_lapic_t  g_lapics[MAX_CPUS];
extern size_t       g_lapic_count;
extern hal_lapic_t *g_lapic_bsp;
extern uint64_t     g_lapic_ticks_per_sec;

/* ========================================================================= */
/* API                                                                       */
/* ========================================================================= */

void hal_apic_parse_madt(void);
void hal_apic_init(uint32_t timer_hz);

void hal_lapic_map(void);
uint32_t hal_lapic_gid(void);
hal_lapic_t *hal_lapic_current(void);
hal_lapic_t *hal_lapic_by_id(uint32_t id);
hal_lapic_t *hal_lapic_register(uint32_t id, uint32_t flags);

uint32_t hal_lapic_read_reg(uint32_t reg);
void     hal_lapic_write_reg(uint32_t reg, uint32_t val);
void     hal_lapic_eoi(void);

void hal_lapic_init_bsp(void);
void hal_lapic_init_ap(hal_lapic_t *lap);
void hal_lapic_timer_start(hal_lapic_t *lap, uint8_t vector, uint32_t hz);

int  hal_apic_start_cpu(hal_lapic_t *lap, uint64_t trampoline_pa);

void hal_ioapic_init(void);
void hal_ioapic_route_gsi(uint32_t gsi, uint8_t vector, uint8_t dest);
void hal_ioapic_bind_irq(uint32_t gsi, uint8_t vec, uint8_t dest);
void hal_ioapic_enable_irq(uint32_t gsi);
void hal_ioapic_disable_irq(uint32_t gsi);

uint32_t hal_ioapic_read(uint8_t reg);
void     hal_ioapic_write(uint8_t reg, uint32_t val);

#endif /* HAL_APIC_H */