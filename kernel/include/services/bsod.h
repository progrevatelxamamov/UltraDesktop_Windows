#ifndef ULTRA_BSOD_H
#define ULTRA_BSOD_H

#include <stdint.h>

/* Синий экран смерти на случай критических ошибок всех мастей:
 * падение ядра (исключение), потеря корневого диска, фатальная
 * ошибка драйвера. Функция никогда не возвращает. */

struct interrupt_frame;

void bsod_panic(const char *reason, const char *detail);
void bsod_panic_frame(struct interrupt_frame *frame, const char *reason);

#endif /* ULTRA_BSOD_H */
