#ifndef DRV_RTC_H
#define DRV_RTC_H

#include <stdint.h>
#include <stdbool.h>
#include <services/globaltimeservice.h>

/* Инициализация RTC, чтение даты и синхронизация globaltimeservice */
bool rtc_init(void);

/* Текущее время с часов CMOS (UTC), без регистрации в globaltimeservice. */
bool rtc_read_tm(time_tm_t *out);

#endif /* DRV_RTC_H */