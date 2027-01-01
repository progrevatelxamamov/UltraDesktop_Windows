#ifndef BATTERY_H
#define BATTERY_H

#include <stddef.h>

/* Формирует текст состояния первой батареи ACPI (PNP0C0A) в формате
 * ключ=значение, как uevent у /sys/class/power_supply:
 * POWER_SUPPLY_STATUS, _CAPACITY, _ENERGY_NOW/_CHARGE_NOW и т.д.
 * Если батареи нет, возвращается POWER_SUPPLY_PRESENT=0.
 * Возвращает malloc-буфер (освободить через free) или NULL при нехватке памяти. */
char *battery_snapshot(size_t *len_out);

/* Регистрирует /sys/class/power_supply/{BAT0,AC} (вызывается из vfs_sysfs_register). */
void battery_sysfs_register(void);

#endif
