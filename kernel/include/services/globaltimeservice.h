#ifndef SERVICES_GLOBALTIMESERVICE_H
#define SERVICES_GLOBALTIMESERVICE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Структура календарного времени (аналог struct tm из C time.h) */
typedef struct {
    int32_t year;   /* Полный год, например 2025 */
    int32_t month;  /* 1 - 12 */
    int32_t day;    /* 1 - 31 */
    int32_t hour;   /* 0 - 23 */
    int32_t min;    /* 0 - 59 */
    int32_t sec;    /* 0 - 59 */
    int32_t wday;   /* День недели: 0 = Воскресенье, 1 = Понедельник ... 6 = Суббота */
} time_tm_t;

/* Инициализация службы */
void time_init(void);

/* ========================================================================= */
/*                         МОНОТОННЫЙ АПТАЙМ ЯДРА                            */
/* ========================================================================= */

/* Наносекунды с момента старта ядра */
uint64_t time_get_uptime_ns(void);

/* Миллисекунды с момента старта ядра (используется lwIP sys_now) */
uint32_t time_get_uptime_ms(void);

/* Секунды с момента старта ядра */
uint32_t time_get_uptime_sec(void);

/* ========================================================================= */
/*                     РЕАЛЬНОЕ ВРЕМЯ (WALL-CLOCK / UTC)                    */
/* ========================================================================= */

/* Установка базовой метки UTC (вызывается драйвером RTC при загрузке) */
void time_set_realtime_epoch(int64_t epoch_sec);

/* Текущее время в секундах POSIX Epoch (с 1 января 1970 UTC) */
int64_t time_get_realtime_epoch_sec(void);

/* Текущее время в миллисекундах POSIX Epoch */
int64_t time_get_realtime_epoch_ms(void);

/* ========================================================================= */
/*                          ЧАСОВЫЕ ПОЯСА И ФОРМАТ                           */
/* ========================================================================= */

/* Настройка часового пояса (offset_min: смещение в минутах от UTC, например +180 для MSK) */
void time_set_timezone(int32_t offset_minutes, const char *tz_name);

int32_t time_get_timezone_offset(void);
const char *time_get_timezone_name(void);

/* Преобразование эпохи в структуру time_tm_t */
void time_epoch_to_tm(int64_t epoch_sec, int32_t offset_min, time_tm_t *out_tm);

/* Преобразование календарного времени в эпоху UTC */
int64_t time_tm_to_epoch(const time_tm_t *tm);

/* Запись форматированной строки времени ядра: "YYYY-MM-DD HH:MM:SS TZ" */
void time_format_now(char *buf, size_t buf_size);

#endif /* SERVICES_GLOBALTIMESERVICE_H */