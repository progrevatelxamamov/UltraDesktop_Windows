#include "cpu/timers/pit.h"
#include "cpu/pic.h"
#include <io.h>

#define PIT_CH0_DATA   0x40
#define PIT_CMD        0x43
#define PIT_BASE_FREQ  1193182ULL

static volatile uint64_t g_ticks = 0;
static uint32_t g_hz = 1000;
static uint64_t g_ns_per_tick = 1000000ULL;
static bool g_pit_enabled = false;

/* Слабый хук: можно переопределить в планировщике */
__attribute__((weak)) void kernel_timer_tick(void) { }

void pit_init(uint32_t frequency_hz) {
    if (frequency_hz < 19) frequency_hz = 19;
    if (frequency_hz > PIT_BASE_FREQ) frequency_hz = (uint32_t)PIT_BASE_FREQ;

    g_hz = frequency_hz;
    uint32_t divisor = (uint32_t)(PIT_BASE_FREQ / frequency_hz);
    if (divisor == 0) divisor = 1;
    if (divisor > 0xFFFF) divisor = 0xFFFF;

    /* Channel 0, lobyte/hibyte, mode 2 (rate generator), binary */
    outb(PIT_CMD, 0x34);
    outb(PIT_CH0_DATA, (uint8_t)(divisor & 0xFF));
    outb(PIT_CH0_DATA, (uint8_t)((divisor >> 8) & 0xFF));

    g_ns_per_tick = 1000000000ULL / g_hz;
    g_ticks = 0;

    pic_unmask(0); /* IRQ0 */
    g_pit_enabled = true;
}

uint64_t pit_get_ticks(void) { return g_ticks; }
uint32_t pit_get_frequency(void) { return g_hz; }

uint64_t pit_get_nanoseconds_since_boot(void) {
    return g_ticks * g_ns_per_tick;
}

/* Чтение текущего значения counter 0 (latch + low/high) */
static inline uint16_t pit_read_counter0(void) {
    outb(PIT_CMD, 0x00);
    uint8_t lo = inb(PIT_CH0_DATA);
    uint8_t hi = inb(PIT_CH0_DATA);
    return (uint16_t)lo | ((uint16_t)hi << 8);
}

void pit_stall_usec(uint64_t usec) {
    /* Переводим микросекунды в тики PIT */
    uint64_t total = (uint64_t)(((__uint128_t)usec * PIT_BASE_FREQ) / 1000000ULL);
    if (total == 0) return;

    uint16_t prev = pit_read_counter0();
    uint64_t elapsed = 0;

    while (elapsed < total) {
        uint16_t cur = pit_read_counter0();
        if (cur <= prev)
            elapsed += (uint64_t)(prev - cur);
        else
            elapsed += (uint64_t)(prev + (0x10000u - cur));
        prev = cur;
    }
}

void pit_sleep_ms(uint64_t ms) {
    uint64_t target = g_ticks + (ms * g_hz) / 1000;
    while (g_ticks < target) {
        /* Требует включённых прерываний (IF=1) */
        __asm__ volatile("hlt");
    }
}

void pit_disable(void) {
    if (!g_pit_enabled)
        return;

    /* 1. Маскируем IRQ0 в PIC (или в IOAPIC, если он активен) */
    pic_mask(0);

    /*
     * 2. Программируем канал 0 в mode 0 (interrupt on terminal count)
     *    с counter = 0 (65536). В mode 0 счётчик досчитает до 0,
     *    сгенерирует одно прерывание и остановится.
     *    IRQ0 замаскирован, так что это прерывание не дойдёт.
     */
    outb(PIT_CMD, 0x30);          /* channel 0, lobyte/hibyte, mode 0, binary */
    outb(PIT_CH0_DATA, 0x00);
    outb(PIT_CH0_DATA, 0x00);

    g_pit_enabled = false;
}

bool pit_is_enabled(void) { return g_pit_enabled; }

void pit_on_irq0(void) {
    if (!g_pit_enabled)
        return;
    g_ticks++;
    kernel_timer_tick();
}