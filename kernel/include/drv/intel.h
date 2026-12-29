#ifndef DRV_INTEL_H
#define DRV_INTEL_H

#include <stdint.h>
#include <stdbool.h>

/* Регистрация Intel iGPU в drvm (класс 03:00, vendor 8086) */
void intel_driver_register(void);

/* Зеркальные NVIDIA (nvidia.h) функции выходов для fbdriver:
   lit - драйвер поднял выходы; first/second_fb - кадры выходов
   (адрес, ширина, высота, шаг строки в байтах; второй может отсутствовать). */
bool intel_disp_lit(void);
volatile uint8_t *intel_first_fb(uint32_t *w, uint32_t *h, uint32_t *pitch);
volatile uint8_t *intel_second_fb(uint32_t *w, uint32_t *h, uint32_t *pitch);
/* idx 0/1: кадр в порядке BGRx (нужен обмен R/B при выводе), иначе XRGB8888 */
bool intel_fb_swaprb(int idx);

#endif
