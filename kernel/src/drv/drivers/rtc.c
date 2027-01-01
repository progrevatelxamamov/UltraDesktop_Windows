#include "drv/drivers/rtc.h"
#include <services/globaltimeservice.h>
#include <kpcontrol.h>
#include <stb.h>

#define RTC_PORT_INDEX          0x70
#define RTC_PORT_DATA           0x71

#define RTC_REG_SEC             0x00
#define RTC_REG_MIN             0x02
#define RTC_REG_HOUR            0x04
#define RTC_REG_DAY             0x07
#define RTC_REG_MONTH           0x08
#define RTC_REG_YEAR            0x09
#define RTC_REG_STATUS_A        0x0A
#define RTC_REG_STATUS_B        0x0B
#define RTC_REG_CENTURY         0x32

static inline uint8_t cmos_read(uint8_t reg) {
    __asm__ volatile("outb %0, %1" :: "a"((uint8_t)(reg & 0x7F)), "Nd"((uint16_t)RTC_PORT_INDEX));
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"((uint16_t)RTC_PORT_DATA));
    return ret;
}

/* Проверка флага Update-In-Progress (бит 7 регистра статуса A) */
static inline bool rtc_is_updating(void) {
    return (cmos_read(RTC_REG_STATUS_A) & 0x80) != 0;
}

static inline uint8_t bcd_to_bin(uint8_t val) {
    return ((val >> 4) * 10) + (val & 0x0F);
}

/* Читает часы CMOS и переводит в календарное время (UTC). Не трогает
 * globaltimeservice: пригодно и для /sys (чтение каждый раз). */
bool rtc_read_tm(time_tm_t *out) {
    uint64_t flags = kp_irq_save_disable();

    /* 1. Ждём завершения обновления RTC */
    uint32_t timeout = 100000;
    while (rtc_is_updating() && --timeout) {
        __asm__ volatile("pause");
    }

    /* 2. Читаем регистры дважды до совпадения (защита от разрыва при смене секунды) */
    uint8_t sec, min, hour, day, month, year, century = 0;
    uint8_t last_sec, last_min, last_hour, last_day, last_month, last_year, last_century;

    sec     = cmos_read(RTC_REG_SEC);
    min     = cmos_read(RTC_REG_MIN);
    hour    = cmos_read(RTC_REG_HOUR);
    day     = cmos_read(RTC_REG_DAY);
    month   = cmos_read(RTC_REG_MONTH);
    year    = cmos_read(RTC_REG_YEAR);
    century = cmos_read(RTC_REG_CENTURY);

    do {
        last_sec     = sec;
        last_min     = min;
        last_hour    = hour;
        last_day     = day;
        last_month   = month;
        last_year    = year;
        last_century = century;

        timeout = 100000;
        while (rtc_is_updating() && --timeout) __asm__ volatile("pause");

        sec     = cmos_read(RTC_REG_SEC);
        min     = cmos_read(RTC_REG_MIN);
        hour    = cmos_read(RTC_REG_HOUR);
        day     = cmos_read(RTC_REG_DAY);
        month   = cmos_read(RTC_REG_MONTH);
        year    = cmos_read(RTC_REG_YEAR);
        century = cmos_read(RTC_REG_CENTURY);
    } while (sec != last_sec || min != last_min || hour != last_hour ||
             day != last_day || month != last_month || year != last_year ||
             century != last_century);

    uint8_t status_b = cmos_read(RTC_REG_STATUS_B);
    kp_irq_restore(flags);

    /* 3. Преобразование BCD -> Binary (если бит 2 в Register B равен 0) */
    bool is_bcd = !(status_b & 0x04);
    if (is_bcd) {
        sec   = bcd_to_bin(sec);
        min   = bcd_to_bin(min);
        hour  = ((hour & 0x7F) ? bcd_to_bin(hour & 0x7F) : 0) | (hour & 0x80);
        day   = bcd_to_bin(day);
        month = bcd_to_bin(month);
        year  = bcd_to_bin(year);
        if (century != 0) {
            century = bcd_to_bin(century);
        }
    }

    /* 4. Обработка 12-часового формата (бит 1 в Register B) */
    if (!(status_b & 0x02) && (hour & 0x80)) {
        hour = ((hour & 0x7F) + 12) % 24;
    }

    /* 5. Вычисление полного года */
    int32_t full_year = 0;
    if (century != 0) {
        full_year = (int32_t)century * 100 + (int32_t)year;
    } else {
        full_year = (year < 70) ? (2000 + year) : (1900 + year);
    }

    out->year  = full_year;
    out->month = month;
    out->day   = day;
    out->hour  = hour;
    out->min   = min;
    out->sec   = sec;
    out->wday  = 0;
    return true;
}

bool rtc_init(void) {
    time_tm_t tm;
    if (!rtc_read_tm(&tm))
        return false;

    int64_t epoch_sec = time_tm_to_epoch(&tm);

    /* Регистрация времени в globaltimeservice */
    time_set_realtime_epoch(epoch_sec);

    kprintf(0, "[rtc] Hardware Clock read: %04d-%02d-%02d %02d:%02d:%02d (Epoch: %lld)\n\r",
            tm.year, tm.month, tm.day, tm.hour, tm.min, tm.sec, (long long)epoch_sec);
    return true;
}