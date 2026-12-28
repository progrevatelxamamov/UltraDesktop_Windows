#ifndef DRV_RTC_H
#define DRV_RTC_H

#include <stdint.h>
#include <stdbool.h>

/* Инициализация RTC, чтение даты и синхронизация globaltimeservice */
bool rtc_init(void);

#endif /* DRV_RTC_H */