#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <limine.h>
#include <klog.h>
#include <io.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <cpu/pic.h>
#include <cpu/timers/pit.h>
#include <uacpi/tables.h>
#include <services/hal_apic.h>

extern struct limine_hhdm_request dump_of_hhdm_request;
extern int      kprintf(uint64_t display_id, const char *fmt, ...);

#ifndef PAGE_SIZE
#define PAGE_SIZE 0x1000ULL
#endif

#define MSR_APICBASE        0x1B
#define APICBASE_BSP        (1ULL << 8)
#define APICBASE_X2APIC     (1ULL << 10)
#define APICBASE_EN         (1ULL << 11)
#define APICBASE_PHYSADDR   0x000FFFFFFFFFF000ULL

/* -------------------------------------------------------------------------- */
/* Глобальные состояния                                                       */
/* -------------------------------------------------------------------------- */

hal_lapic_t  g_lapics[MAX_CPUS];
size_t       g_lapic_count = 0;
hal_lapic_t *g_lapic_bsp   = NULL;
uint64_t     g_lapic_ticks_per_sec = 0;

static uint64_t lapic_pa = 0;
static uint64_t lapic_va = 0;

static uint64_t ioapic_pa = 0;
static uint64_t ioapic_va = 0;
static size_t   ioapic_pins = 0;

static uint32_t g_lapic_timer_hz = 1000;
static uint8_t  g_lapic_timer_vector = LAPIC_TIMER_VECTOR;

/* ISO (Interrupt Source Override) из MADT */
struct iso_entry {
    uint32_t gsi;
    uint16_t flags;
    bool     valid;
};
static struct iso_entry g_iso[32];
static size_t g_iso_count = 0;

static uint16_t iso_lookup(uint32_t gsi) {
    for (size_t i = 0; i < g_iso_count; i++) {
        if (g_iso[i].valid && g_iso[i].gsi == gsi)
            return g_iso[i].flags;
    }
    return 0xFFFF; /* нет переопределения */
}

/* -------------------------------------------------------------------------- */
/* MMIO helpers                                                               */
/* -------------------------------------------------------------------------- */

static void *hal_map_mmio(uint64_t pa) {
    uint64_t hhdm = dump_of_hhdm_request.response->offset;
    uint64_t pa_aligned = pa & ~(PAGE_SIZE - 1);
    uint64_t va_aligned = hhdm + pa_aligned;

    vmm_map_page(get_kernel_pml4(), pa_aligned, va_aligned,
                 PTE_PRESENT | PTE_WRITABLE | PTE_NX);
    return (void *)(hhdm + pa);
}

/* -------------------------------------------------------------------------- */
/* LAPIC                                                                      */
/* -------------------------------------------------------------------------- */

uint32_t hal_lapic_read_reg(uint32_t reg) {
    if (!lapic_va) return 0;
    return *(volatile uint32_t *)((uint8_t *)lapic_va + reg);
}

void hal_lapic_write_reg(uint32_t reg, uint32_t val) {
    if (!lapic_va) return;
    *(volatile uint32_t *)((uint8_t *)lapic_va + reg) = val;
}

void hal_lapic_eoi(void) {
    hal_lapic_write_reg(LAPIC_EOI, 0);
}

uint32_t hal_lapic_gid(void) {
    return (hal_lapic_read_reg(LAPIC_ID) >> LAPIC_ID_SHIFT) & 0xFF;
}

hal_lapic_t *hal_lapic_by_id(uint32_t id) {
    for (size_t i = 0; i < g_lapic_count; i++) {
        if (g_lapics[i].id == id)
            return &g_lapics[i];
    }
    return NULL;
}

hal_lapic_t *hal_lapic_current(void) {
    uint32_t id = hal_lapic_gid();
    hal_lapic_t *lap = hal_lapic_by_id(id);
    if (!lap)
        return g_lapic_bsp;
    return lap;
}

hal_lapic_t *hal_lapic_register(uint32_t id, uint32_t flags) {
    if (id >= MAX_CPUS) {
        klog_loginfo("[APIC] CPU id %u >= MAX_CPUS\n\r", id);
        return NULL;
    }

    hal_lapic_t *lap = hal_lapic_by_id(id);
    if (lap) {
        lap->enabled        = (flags & 1) != 0;
        lap->online_capable = (flags & 2) != 0;
        return lap;
    }

    if (g_lapic_count >= MAX_CPUS) {
        klog_loginfo("[APIC] too many CPUs\n\r");
        return NULL;
    }

    lap = &g_lapics[g_lapic_count];
    lap->id = id;
    lap->index = (uint32_t)g_lapic_count;
    lap->bsp = false;
    lap->enabled = (flags & 1) != 0;
    lap->online_capable = (flags & 2) != 0;
    lap->online = false;
    lap->timer_initial = 0;
    lap->timer_hz = 0;

    g_lapic_count++;
    return lap;
}

void hal_lapic_map(void) {
    if (!lapic_pa)
        lapic_pa = 0xFEE00000ULL;

    lapic_va = (uint64_t)hal_map_mmio(lapic_pa);
    klog_loginfo("[APIC] LAPIC pa=0x%llx va=0x%llx id=%u\n\r",
                 (unsigned long long)lapic_pa,
                 (unsigned long long)lapic_va,
                 hal_lapic_gid());
}

static void hal_lapic_calibrate(void) {
    hal_lapic_write_reg(LAPIC_DCR_TIMER, LAPIC_DCRT_DIV1);
    hal_lapic_write_reg(LAPIC_ICR_TIMER, 0xFFFFFFFFu);

    uint32_t start = hal_lapic_read_reg(LAPIC_CCR_TIMER);
    pit_stall_usec(10000); /* 10 ms */
    uint32_t end = hal_lapic_read_reg(LAPIC_CCR_TIMER);

    hal_lapic_write_reg(LAPIC_ICR_TIMER, 0);

    uint32_t ticks = start - end;
    if (ticks == 0) {
        klog_loginfo("[APIC] LAPIC calibrate failed (PIT not running?)\n\r");
        g_lapic_ticks_per_sec = 100000000ULL;
        return;
    }

    g_lapic_ticks_per_sec = (uint64_t)ticks * 100ULL;
    klog_loginfo("[APIC] LAPIC timer: %u ticks/10ms -> %llu Hz\n\r",
                 ticks, (unsigned long long)g_lapic_ticks_per_sec);
}

void hal_lapic_timer_start(hal_lapic_t *lap, uint8_t vector, uint32_t hz) {
    if (!lap) return;
    if (hz == 0) hz = 1000;

    g_lapic_timer_vector = vector;

    uint32_t initial = (uint32_t)(g_lapic_ticks_per_sec / hz);
    if (initial == 0)
        initial = 1;

    lap->timer_hz = hz;
    lap->timer_initial = initial;

    hal_lapic_write_reg(LAPIC_DCR_TIMER, LAPIC_DCRT_DIV1);
    hal_lapic_write_reg(LAPIC_LVT_TMR, LAPIC_TMR_TM | (vector & 0xFF));
    hal_lapic_write_reg(LAPIC_ICR_TIMER, initial);

    klog_loginfo("[APIC] timer CPU%u vector=0x%x hz=%u initial=%u\n\r",
                 lap->id, vector, hz, initial);
}

void hal_lapic_init_bsp(void) {
    hal_lapic_t *bsp = hal_lapic_current();
    if (!bsp) {
        bsp = hal_lapic_register(hal_lapic_gid(), 1);
    }
    if (!bsp) {
        klog_loginfo("[APIC] no BSP LAPIC!\n\r");
        return;
    }

    g_lapic_bsp = bsp;
    bsp->bsp = true;

    uint64_t base = rdmsr(MSR_APICBASE);
    base &= ~APICBASE_X2APIC; /* работаем в xAPIC (MMIO) */
    base |= APICBASE_EN;
    wrmsr(MSR_APICBASE, base);

    hal_lapic_write_reg(LAPIC_TPR, 0);
    hal_lapic_write_reg(LAPIC_EOI, 0);
    hal_lapic_write_reg(LAPIC_SVR, LAPIC_SVR_ENABLE | APIC_SPURIOUS_VECTOR);

    /* Маскируем все LVT */
    hal_lapic_write_reg(LAPIC_LVT_TMR, LAPIC_TMR_M);
    hal_lapic_write_reg(LAPIC_LVT_LINT0, LAPIC_LINT_M);
    hal_lapic_write_reg(LAPIC_LVT_LINT1, LAPIC_LINT_M);
    hal_lapic_write_reg(LAPIC_LVT_PMC, LAPIC_PMC_M);
    hal_lapic_write_reg(LAPIC_LVT_THM, LAPIC_THM_M);
    hal_lapic_write_reg(LAPIC_LVT_ERR, LAPIC_ERR_M);
    hal_lapic_write_reg(LAPIC_LVT_CMCI, 0x10000); /* mask CMCI */

    hal_lapic_write_reg(LAPIC_DCR_TIMER, LAPIC_DCRT_DIV1);

    hal_lapic_calibrate();
    hal_lapic_timer_start(bsp, LAPIC_TIMER_VECTOR, g_lapic_timer_hz);

    bsp->online = true;
}

void hal_lapic_init_ap(hal_lapic_t *lap) {
    if (!lap) return;

    uint64_t base = rdmsr(MSR_APICBASE);
    base &= ~APICBASE_X2APIC;
    base |= APICBASE_EN;
    wrmsr(MSR_APICBASE, base);

    hal_lapic_write_reg(LAPIC_TPR, 0);
    hal_lapic_write_reg(LAPIC_EOI, 0);
    hal_lapic_write_reg(LAPIC_SVR, LAPIC_SVR_ENABLE | APIC_SPURIOUS_VECTOR);

    hal_lapic_write_reg(LAPIC_LVT_TMR, LAPIC_TMR_M);
    hal_lapic_write_reg(LAPIC_LVT_LINT0, LAPIC_LINT_M);
    hal_lapic_write_reg(LAPIC_LVT_LINT1, LAPIC_LINT_M);
    hal_lapic_write_reg(LAPIC_LVT_PMC, LAPIC_PMC_M);
    hal_lapic_write_reg(LAPIC_LVT_THM, LAPIC_THM_M);
    hal_lapic_write_reg(LAPIC_LVT_ERR, LAPIC_ERR_M);
    hal_lapic_write_reg(LAPIC_LVT_CMCI, 0x10000);

    hal_lapic_write_reg(LAPIC_DCR_TIMER, LAPIC_DCRT_DIV1);

    if (lap->timer_initial) {
        uint8_t vec = g_lapic_timer_vector ? g_lapic_timer_vector
                                           : LAPIC_TIMER_VECTOR;
        hal_lapic_write_reg(LAPIC_LVT_TMR, LAPIC_TMR_TM | (vec & 0xFF));
        hal_lapic_write_reg(LAPIC_ICR_TIMER, lap->timer_initial);
    }

    lap->online = true;
}

/* -------------------------------------------------------------------------- */
/* IPI / SMP                                                                  */
/* -------------------------------------------------------------------------- */

static void lapic_icr_wait(void) {
    while (hal_lapic_read_reg(LAPIC_ICRLO) & LAPIC_DLSTAT_BUSY)
        __asm__ volatile("pause");
}

void hal_lapic_send_ipi(uint32_t dest_id, uint32_t icrlo) {
    hal_lapic_write_reg(LAPIC_ICRHI, (dest_id & 0xFF) << 24);
    hal_lapic_write_reg(LAPIC_ICRLO, icrlo);
    lapic_icr_wait();
}

static void hal_lapic_send_init(uint32_t dest_id) {
    hal_lapic_write_reg(LAPIC_ESR, 0);
    (void)hal_lapic_read_reg(LAPIC_ESR);

    hal_lapic_write_reg(LAPIC_ICRHI, (dest_id & 0xFF) << 24);
    hal_lapic_write_reg(LAPIC_ICRLO, LAPIC_DLMODE_INIT | LAPIC_LEVEL_ASSERT);
    lapic_icr_wait();

    pit_stall_usec(10000); /* 10 ms */

    hal_lapic_write_reg(LAPIC_ICRHI, (dest_id & 0xFF) << 24);
    hal_lapic_write_reg(LAPIC_ICRLO,
                        LAPIC_DLMODE_INIT | LAPIC_TRIGGER_LEVEL |
                        LAPIC_LEVEL_DEASSERT);
    lapic_icr_wait();
}

static void hal_lapic_send_startup(uint32_t dest_id, uint64_t pa) {
    hal_lapic_write_reg(LAPIC_ESR, 0);
    (void)hal_lapic_read_reg(LAPIC_ESR);

    hal_lapic_write_reg(LAPIC_ICRHI, (dest_id & 0xFF) << 24);
    hal_lapic_write_reg(LAPIC_ICRLO,
                        (uint32_t)((pa >> 12) & 0xFF) |
                        LAPIC_DLMODE_STARTUP | LAPIC_LEVEL_ASSERT);
    lapic_icr_wait();
}

int hal_apic_start_cpu(hal_lapic_t *lap, uint64_t trampoline_pa) {
    if (!lap || lap->bsp)
        return -1;

    if (trampoline_pa >= 0x100000ULL || (trampoline_pa & 0xFFF)) {
        klog_loginfo("[APIC] trampoline 0x%llx must be <1MB and page-aligned\n\r",
                     (unsigned long long)trampoline_pa);
        return -1;
    }

    __asm__ volatile("wbinvd" ::: "memory");

    hal_lapic_send_init(lap->id);
    pit_stall_usec(10000);

    hal_lapic_send_startup(lap->id, trampoline_pa);
    pit_stall_usec(200);

    hal_lapic_send_startup(lap->id, trampoline_pa);
    pit_stall_usec(200);

    /* Ждём, пока AP вызовет hal_lapic_init_ap() */
    for (int i = 0; i < 1000 && !lap->online; i++)
        pit_stall_usec(1000);

    return lap->online ? 0 : -1;
}

/* -------------------------------------------------------------------------- */
/* IOAPIC                                                                     */
/* -------------------------------------------------------------------------- */

uint32_t hal_ioapic_read(uint8_t reg) {
    if (!ioapic_va) return 0;
    *(volatile uint32_t *)((uint8_t *)ioapic_va + IOAPIC_IOREGSEL) = reg;
    return *(volatile uint32_t *)((uint8_t *)ioapic_va + IOAPIC_IOWIN);
}

void hal_ioapic_write(uint8_t reg, uint32_t val) {
    if (!ioapic_va) return;
    *(volatile uint32_t *)((uint8_t *)ioapic_va + IOAPIC_IOREGSEL) = reg;
    *(volatile uint32_t *)((uint8_t *)ioapic_va + IOAPIC_IOWIN) = val;
}

void hal_ioapic_route_gsi(uint32_t gsi, uint8_t vector, uint8_t dest) {
    if (gsi >= ioapic_pins)
        return;

    uint32_t pol = 0, trig = 0;
    uint16_t flags = iso_lookup(gsi);

    if (flags != 0xFFFF) {
        uint8_t p = flags & 3;
        uint8_t t = (flags >> 2) & 3;
        if (p == 3) pol = IOAPIC_POL_LOW;
        if (t == 3) trig = IOAPIC_TRIG_LEVEL;
    } else {
        /* Эвристика: ISA (GSI < 16) — edge/high, PCI — level/low */
        if (gsi >= 16) {
            pol = IOAPIC_POL_LOW;
            trig = IOAPIC_TRIG_LEVEL;
        }
    }

    uint64_t data = ((uint64_t)(dest & 0xFF) << IOAPIC_DES_SHIFT) |
                    IOAPIC_DEM_PHYS | IOAPIC_DEL_FIXED | IOAPIC_MSK |
                    (vector & 0xFF) | pol | trig;

    hal_ioapic_write((uint8_t)(IOAPIC_REDTBL + gsi * 2),
                     (uint32_t)(data & 0xFFFFFFFF));
    hal_ioapic_write((uint8_t)(IOAPIC_REDTBL + gsi * 2 + 1),
                     (uint32_t)(data >> 32));
}

void hal_ioapic_bind_irq(uint32_t gsi, uint8_t vec, uint8_t dest) {
    hal_ioapic_route_gsi(gsi, vec, dest);
}

void hal_ioapic_enable_irq(uint32_t gsi) {
    if (gsi >= ioapic_pins)
        return;
    uint8_t reg = (uint8_t)(IOAPIC_REDTBL + gsi * 2);
    uint32_t lo = hal_ioapic_read(reg);
    lo &= ~IOAPIC_MSK;
    hal_ioapic_write(reg, lo);
}

void hal_ioapic_disable_irq(uint32_t gsi) {
    if (gsi >= ioapic_pins)
        return;
    uint8_t reg = (uint8_t)(IOAPIC_REDTBL + gsi * 2);
    uint32_t lo = hal_ioapic_read(reg);
    lo |= IOAPIC_MSK;
    hal_ioapic_write(reg, lo);
}

void hal_ioapic_init(void) {
    if (!ioapic_pa)
        ioapic_pa = 0xFEC00000ULL;

    ioapic_va = (uint64_t)hal_map_mmio(ioapic_pa);

    uint32_t ver = hal_ioapic_read(IOAPIC_VER);
    ioapic_pins = ((ver >> 16) & 0xFF) + 1;

    for (size_t i = 0; i < ioapic_pins; i++)
        hal_ioapic_disable_irq((uint32_t)i);

    klog_loginfo("[APIC] IOAPIC pa=0x%llx ver=0x%x id=%u pins=%zu\n\r",
                 (unsigned long long)ioapic_pa, ver, ver & 0xFF, ioapic_pins);
}

/* -------------------------------------------------------------------------- */
/* MADT                                                                       */
/* -------------------------------------------------------------------------- */

void hal_apic_parse_madt(void) {
    uacpi_table tbl;

    if (uacpi_table_find_by_signature("APIC", &tbl) != UACPI_STATUS_OK) {
        klog_loginfo("[APIC] MADT not found, using fallback addresses\n\r");
        lapic_pa  = 0xFEE00000ULL;
        ioapic_pa = 0xFEC00000ULL;
        return;
    }

    uint8_t *p = (uint8_t *)tbl.hdr;

    uint32_t length = *(uint32_t *)(p + 4);
    lapic_pa = *(uint32_t *)(p + 36);

    uint8_t *e   = p + 44;
    uint8_t *end = p + length;

    while (e + 2 <= end) {
        uint8_t type = e[0];
        uint8_t len  = e[1];

        if (len < 2 || e + len > end)
            break;

        switch (type) {
        case 0: /* Processor Local APIC */
            if (len >= 8) {
                uint8_t apic_id = e[3];
                uint32_t flags  = *(uint32_t *)(e + 4);
                hal_lapic_register(apic_id, flags);
            }
            break;

        case 1: /* IOAPIC */
            if (len >= 12 && !ioapic_pa) {
                ioapic_pa = *(uint32_t *)(e + 4);
            }
            break;

        case 2: /* Interrupt Source Override */
            if (len >= 10 && g_iso_count < 32) {
                g_iso[g_iso_count].gsi   = *(uint32_t *)(e + 4);
                g_iso[g_iso_count].flags = *(uint16_t *)(e + 8);
                g_iso[g_iso_count].valid = true;
                g_iso_count++;
            }
            break;

        case 5: /* Local APIC Address Override */
            if (len >= 12) {
                lapic_pa = *(uint64_t *)(e + 4);
            }
            break;

        case 9: /* Processor Local x2APIC */
            if (len >= 16) {
                uint32_t id    = *(uint32_t *)(e + 4);
                uint32_t flags = *(uint32_t *)(e + 8);
                hal_lapic_register(id, flags);
            }
            break;

        default:
            break;
        }

        e += len;
    }

    klog_loginfo("[APIC] MADT: %zu CPUs, LAPIC pa=0x%llx, IOAPIC pa=0x%llx\n\r",
                 g_lapic_count,
                 (unsigned long long)lapic_pa,
                 (unsigned long long)ioapic_pa);

    uacpi_table_unref(&tbl);
}

/* -------------------------------------------------------------------------- */
/* Init                                                                       */
/* -------------------------------------------------------------------------- */

void hal_apic_init(uint32_t timer_hz) {
    g_lapic_timer_hz = timer_hz ? timer_hz : 1000;

    hal_apic_parse_madt();
    hal_lapic_map();
    hal_ioapic_init();

    /* PIC больше не нужен */
    pic_disable();

    hal_lapic_init_bsp();

    /* LAPIC timer работает, PIT больше не нужен.
     * ВАЖНО: калибровка LAPIC уже прошла, поэтому PIT можно выключать. */
    pit_disable();
}