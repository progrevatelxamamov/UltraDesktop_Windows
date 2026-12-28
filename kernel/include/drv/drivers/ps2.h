#ifndef DRV_PS2_H
#define DRV_PS2_H

#include <stdint.h>
#include <stdbool.h>

/* Инициализация контроллера 8042, клавиатуры и мыши */
bool ps2_init(void);

/* Обработчик прерываний (подключается к IRQ 1 и IRQ 12) */
void ps2_irq_handler(void);

/* Управление светодиодами клавиатуры (Caps, Num, Scroll) */
void ps2_kbd_set_leds(bool num, bool caps, bool scroll);

#endif /* DRV_PS2_H */