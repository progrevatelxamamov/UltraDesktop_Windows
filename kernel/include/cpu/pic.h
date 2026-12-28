#ifndef PIC_H
#define PIC_H

#include <stdint.h>
#include <stdbool.h>

#define PIC_IRQ_BASE   32
#define PIC_IRQ_COUNT  16

void     pic_init(void);
void     pic_eoi(uint8_t irq);
void     pic_mask(uint8_t irq);
void     pic_unmask(uint8_t irq);
void     pic_set_mask(uint16_t mask);
uint16_t pic_get_mask(void);
bool     pic_is_spurious(uint8_t irq);
void pic_disable(void);
bool pic_is_enabled(void);

#endif