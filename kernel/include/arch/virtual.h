#ifndef __ARCH_VIRTUAL_H
#define __ARCH_VIRTUAL_H

#include <stdint.h>

/* OSL: перевод адресов (HHDM offset + реестр MMIO-окон), реализация в ud_osl.c */
uint64_t virt_to_phys(const void *v);
void *phys_to_virt(uint64_t p);

#endif
