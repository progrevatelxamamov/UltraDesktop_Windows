#include "services/globaltimeservice.h"
#include <kpcontrol.h>
#include <stb.h>
#include <io.h>

/* Внешняя функция uACPI или аппаратного таймера ядра */
extern uint64_t uacpi_kernel_get_nanoseconds_since_boot(void);

static int64_t  s_boot_epoch_utc = 0;   /* Время старта ОС по шкале Unix Epoch */
static int32_t  s_tz_offset_min   = 180; /* По умолчанию UTC+3 (Москва / MSK) */
static char     s_tz_name[8]      = "MSK";
static kp_spinlock_t s_time_lock  = {0};

static inline void time_spin_lock(kp_spinlock_t *l, uint64_t *rflags) {
    *rflags = kp_irq_save_disable();
    while (__atomic_test_and_set(&l->locked, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("pause");
    }
}

static inline void time_spin_unlock(kp_spinlock_t *l, uint64_t rflags) {
    __atomic_clear(&l->locked, __ATOMIC_RELEASE);
    kp_irq_restore(rflags);
}

void time_init(void) {
    s_boot_epoch_utc = 0;
    kprintf(0, "[timeservice] Global Time Service initialized (Default TZ: %s UTC%+d)\n\r",
            s_tz_name, s_tz_offset_min / 60);
}

static void cpuid_leaf(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}

/* Частота TSC из CPUID: лист 0x15 (точная), иначе лист 0x16 (base MHz).
 * Возвращает 0, если процессор не сообщает частоту. */
static uint64_t tsc_hz_from_cpuid(void) {
    uint32_t a, b, c, d;
    cpuid_leaf(0, &a, &b, &c, &d);
    if (a >= 0x15) {
        cpuid_leaf(0x15, &a, &b, &c, &d); /* a=denom, b=numer, c=crystal Hz */
        if (a && b && c)
            return (uint64_t)c * b / a;
    }
    if (a >= 0x16) {
        cpuid_leaf(0x16, &a, &b, &c, &d); /* a=base MHz */
        if (a)
            return (uint64_t)a * 1000000ULL;
    }
    return 0;
}

/* Запасной монотонный источник: TSC от первого обращения.
 * Используется, только если счётчик тиков прерываний не растёт. */
static uint64_t s_tsc_hz;
static uint64_t s_tsc_base;
static bool s_tsc_ready;

static uint64_t uptime_from_tsc(void) {
    uint64_t d;
    if (!s_tsc_ready) {
        s_tsc_hz = tsc_hz_from_cpuid();
        if (!s_tsc_hz)
            return 0;
        s_tsc_base = rdtsc();
        s_tsc_ready = true;
    }
    d = rdtsc() - s_tsc_base;
    /* d * 1e9 / hz без переполнения 64-битного произведения */
    return (d / s_tsc_hz) * 1000000000ULL +
           ((d % s_tsc_hz) * 1000000000ULL) / s_tsc_hz;
}

uint64_t time_get_uptime_ns(void) {
    /* Основной источник: счётчик тиков (sched_get_time_ns через uACPI).
     * Если он молчит (ноль), берём TSC, иначе uptime застревает на 0. */
    uint64_t t = uacpi_kernel_get_nanoseconds_since_boot();
    if (t)
        return t;
    return uptime_from_tsc();
}

uint32_t time_get_uptime_ms(void) {
    return (uint32_t)(time_get_uptime_ns() / 1000000ULL);
}

uint32_t time_get_uptime_sec(void) {
    return (uint32_t)(time_get_uptime_ns() / 1000000000ULL);
}

void time_set_realtime_epoch(int64_t epoch_sec) {
    uint64_t flags;
    time_spin_lock(&s_time_lock, &flags);
    
    /* Корректируем базовую точку старта относительно текущего аптайма */
    uint32_t up_sec = time_get_uptime_sec();
    s_boot_epoch_utc = epoch_sec - up_sec;

    time_spin_unlock(&s_time_lock, flags);

    char time_str[64];
    time_format_now(time_str, sizeof(time_str));
    kprintf(0, "[timeservice] Real-time clock synchronized: %s\n\r", time_str);
}

int64_t time_get_realtime_epoch_sec(void) {
    uint64_t flags;
    time_spin_lock(&s_time_lock, &flags);
    int64_t epoch = s_boot_epoch_utc + (int64_t)time_get_uptime_sec();
    time_spin_unlock(&s_time_lock, flags);
    return epoch;
}

int64_t time_get_realtime_epoch_ms(void) {
    uint64_t flags;
    time_spin_lock(&s_time_lock, &flags);
    int64_t epoch_ms = (s_boot_epoch_utc * 1000LL) + (int64_t)time_get_uptime_ms();
    time_spin_unlock(&s_time_lock, flags);
    return epoch_ms;
}

void time_set_timezone(int32_t offset_minutes, const char *tz_name) {
    uint64_t flags;
    time_spin_lock(&s_time_lock, &flags);

    s_tz_offset_min = offset_minutes;
    size_t i = 0;
    while (tz_name && tz_name[i] && i < sizeof(s_tz_name) - 1) {
        s_tz_name[i] = tz_name[i];
        i++;
    }
    s_tz_name[i] = '\0';

    time_spin_unlock(&s_time_lock, flags);
}

int32_t time_get_timezone_offset(void) {
    return s_tz_offset_min;
}

const char *time_get_timezone_name(void) {
    return s_tz_name;
}

/* Дней в месяцах невисокосного года */
static const uint16_t s_days_before_month[12] = {
    0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334
};

static inline bool is_leap_year(int32_t year) {
    return ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
}

void time_epoch_to_tm(int64_t epoch_sec, int32_t offset_min, time_tm_t *out_tm) {
    if (!out_tm) return;

    /* Применяем смещение часового пояса */
    epoch_sec += ((int64_t)offset_min * 60LL);

    int64_t days = epoch_sec / 86400LL;
    int64_t rem_sec = epoch_sec % 86400LL;
    if (rem_sec < 0) {
        rem_sec += 86400LL;
        days--;
    }

    out_tm->hour = (int32_t)(rem_sec / 3600LL);
    out_tm->min  = (int32_t)((rem_sec % 3600LL) / 60LL);
    out_tm->sec  = (int32_t)(rem_sec % 60LL);

    /* 01.01.1970 был четвергом (4) */
    out_tm->wday = (int32_t)((days + 4) % 7);
    if (out_tm->wday < 0) out_tm->wday += 7;

    int32_t year = 1970;
    while (1) {
        int32_t days_in_year = is_leap_year(year) ? 366 : 365;
        if (days >= days_in_year) {
            days -= days_in_year;
            year++;
        } else if (days < 0) {
            year--;
            days += is_leap_year(year) ? 366 : 365;
        } else {
            break;
        }
    }
    out_tm->year = year;

    bool leap = is_leap_year(year);
    int32_t month = 11;
    for (int i = 0; i < 12; i++) {
        int32_t days_before = s_days_before_month[i];
        if (i > 1 && leap) days_before++;

        int32_t days_in_this_month = (i == 1 && leap) ? 29 : (s_days_before_month[(i + 1) % 12] - s_days_before_month[i]);
        if (i == 11) days_in_this_month = 31;

        if (days < days_before + days_in_this_month) {
            month = i;
            days -= days_before;
            break;
        }
    }

    out_tm->month = month + 1;
    out_tm->day   = (int32_t)(days + 1);
}

int64_t time_tm_to_epoch(const time_tm_t *tm) {
    if (!tm) return 0;

    int32_t y = tm->year;
    int32_t m = tm->month;

    /* Сдвиг месяцев (март = месяц 0) для упрощения учета високосных лет */
    if (m <= 2) {
        y -= 1;
        m += 12;
    }

    int64_t era = (y >= 0 ? y : y - 399) / 400;
    uint32_t yoe = (uint32_t)(y - era * 400);
    uint32_t doy = (uint32_t)((153 * (m - 3) + 2) / 5 + tm->day - 1);
    uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + (int64_t)doe - 719468;

    return days * 86400LL + (int64_t)tm->hour * 3600LL + (int64_t)tm->min * 60LL + (int64_t)tm->sec;
}

void time_format_now(char *buf, size_t buf_size) {
    if (!buf || buf_size < 32) return;

    time_tm_t tm;
    time_epoch_to_tm(time_get_realtime_epoch_sec(), s_tz_offset_min, &tm);

    /* Формирование строки: "YYYY-MM-DD HH:MM:SS TZ" */
    char temp[64];
    uint32_t idx = 0;

    #define APPEND_4D(v) do { \
        temp[idx++] = '0' + ((v) / 1000) % 10; \
        temp[idx++] = '0' + ((v) / 100) % 10; \
        temp[idx++] = '0' + ((v) / 10) % 10; \
        temp[idx++] = '0' + (v) % 10; \
    } while(0)

    #define APPEND_2D(v) do { \
        temp[idx++] = '0' + ((v) / 10) % 10; \
        temp[idx++] = '0' + (v) % 10; \
    } while(0)

    APPEND_4D(tm.year);
    temp[idx++] = '-';
    APPEND_2D(tm.month);
    temp[idx++] = '-';
    APPEND_2D(tm.day);
    temp[idx++] = ' ';
    APPEND_2D(tm.hour);
    temp[idx++] = ':';
    APPEND_2D(tm.min);
    temp[idx++] = ':';
    APPEND_2D(tm.sec);
    temp[idx++] = ' ';

    size_t tz_i = 0;
    while (s_tz_name[tz_i] && idx < sizeof(temp) - 1) {
        temp[idx++] = s_tz_name[tz_i++];
    }
    temp[idx] = '\0';

    for (size_t i = 0; i <= idx && i < buf_size; i++) {
        buf[i] = temp[i];
    }
}