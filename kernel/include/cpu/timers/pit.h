#ifndef PIT_H
#define PIT_H

#include <stdint.h>
#include <stdbool.h>

void     pit_init(uint32_t frequency_hz);
uint64_t pit_get_ticks(void);
uint32_t pit_get_frequency(void);
uint64_t pit_get_nanoseconds_since_boot(void);
void     pit_stall_usec(uint64_t usec);
void     pit_sleep_ms(uint64_t ms);
void     pit_on_irq0(void);
void pit_disable(void);
bool pit_is_enabled(void);

#endif