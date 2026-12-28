#include "cpu/pic.h"
#include <io.h>

#define PIC1_CMD   0x20
#define PIC1_DATA  0x21
#define PIC2_CMD   0xA0
#define PIC2_DATA  0xA1
#define PIC_EOI    0x20

static uint16_t g_pic_mask = 0xFFFF; /* все IRQ замаскированы */
static bool g_pic_enabled = false;

void pic_init(void) {
    /* ICW1: начинаем инициализацию, ICW4 нужен */
    outb(PIC1_CMD, 0x11); io_wait();
    outb(PIC2_CMD, 0x11); io_wait();

    /* ICW2: векторы — master 32..39, slave 40..47 */
    outb(PIC1_DATA, PIC_IRQ_BASE);      io_wait();
    outb(PIC2_DATA, PIC_IRQ_BASE + 8);  io_wait();

    /* ICW3: каскад — slave на IRQ2, slave identity = 2 */
    outb(PIC1_DATA, 0x04); io_wait();
    outb(PIC2_DATA, 0x02); io_wait();

    /* ICW4: 8086 mode */
    outb(PIC1_DATA, 0x01); io_wait();
    outb(PIC2_DATA, 0x01); io_wait();

    /* Маскируем всё */
    outb(PIC1_DATA, 0xFF);
    outb(PIC2_DATA, 0xFF);
    g_pic_mask = 0xFFFF;

    g_pic_enabled = true;
}

void pic_set_mask(uint16_t mask) {
    g_pic_mask = mask;
    outb(PIC1_DATA, (uint8_t)(mask & 0xFF));
    outb(PIC2_DATA, (uint8_t)((mask >> 8) & 0xFF));
}

uint16_t pic_get_mask(void) { return g_pic_mask; }

void pic_mask(uint8_t irq) {
    if (irq >= 16) return;
    g_pic_mask |= (uint16_t)(1u << irq);
    uint16_t port = (irq < 8) ? PIC1_DATA : PIC2_DATA;
    uint8_t bit   = irq & 7;
    uint8_t val   = inb(port);
    val |= (uint8_t)(1u << bit);
    outb(port, val);
}

void pic_unmask(uint8_t irq) {
    if (irq >= 16) return;
    g_pic_mask &= (uint16_t)~(1u << irq);
    uint16_t port = (irq < 8) ? PIC1_DATA : PIC2_DATA;
    uint8_t bit   = irq & 7;
    uint8_t val   = inb(port);
    val &= (uint8_t)~(1u << bit);
    outb(port, val);
}

void pic_eoi(uint8_t irq) {
    if (irq >= 8)
        outb(PIC2_CMD, PIC_EOI);
    outb(PIC1_CMD, PIC_EOI);
}

bool pic_is_spurious(uint8_t irq) {
    if (irq != 7 && irq != 15) return false;
    uint8_t isr;
    if (irq == 7) {
        outb(PIC1_CMD, 0x0B);
        isr = inb(PIC1_CMD);
        return (isr & 0x80) == 0;
    } else {
        outb(PIC2_CMD, 0x0B);
        isr = inb(PIC2_CMD);
        return (isr & 0x80) == 0;
    }
}

void pic_disable(void) {
    /* Маскируем все линии — PIC больше не доставляет IRQ */
    pic_set_mask(0xFFFF);

    /*
     * Опционально: переназначаем векторы в неиспользуемый диапазон,
     * чтобы даже spurious-прерывания не конфликтовали с векторами
     * 0x20..0x2F, которые теперь могут быть заняты IOAPIC/другими
     * обработчиками. Достаточно маскировки, но переназначение — чище.
     *
     * ICW1: инициализация
     */
    outb(PIC1_CMD, 0x11); io_wait();
    outb(PIC2_CMD, 0x11); io_wait();
    /* ICW2: новые векторы — например, 0x80..0x8F (резерв) */
    outb(PIC1_DATA, 0x80); io_wait();
    outb(PIC2_DATA, 0x88); io_wait();
    /* ICW3: каскад */
    outb(PIC1_DATA, 0x04); io_wait();
    outb(PIC2_DATA, 0x02); io_wait();
    /* ICW4: 8086 mode */
    outb(PIC1_DATA, 0x01); io_wait();
    outb(PIC2_DATA, 0x01); io_wait();
    /* Снова маскируем всё после реинициализации */
    outb(PIC1_DATA, 0xFF);
    outb(PIC2_DATA, 0xFF);

    g_pic_enabled = false;
}

bool pic_is_enabled(void) { return g_pic_enabled; }