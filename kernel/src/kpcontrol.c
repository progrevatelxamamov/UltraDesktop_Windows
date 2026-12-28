#include "kpcontrol.h"
#include <scheduler/scheduler.h>

bool kp_sem_try_acquire(kp_semaphore_t *s) {
    int32_t c = __atomic_load_n(&s->count, __ATOMIC_RELAXED);
    while (c > 0) {
        if (__atomic_compare_exchange_n(&s->count, &c, c - 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return true;
        }
    }
    return false;
}

bool kp_sem_wait(kp_semaphore_t *s, uint16_t timeout_ms) {
    if (!s) return false;

    /* Быстрый путь */
    if (kp_sem_try_acquire(s))
        return true;

    if (timeout_ms == 0)
        return false;

    bool has_timeout = (timeout_ms != 0xFFFF);
    uint64_t deadline_ns = 0;
    if (has_timeout) {
        deadline_ns = sched_get_time_ns() + ((uint64_t)timeout_ms * 1000000ULL);
    }

    while (!kp_sem_try_acquire(s)) {
        if (has_timeout && sched_get_time_ns() >= deadline_ns) {
            return kp_sem_try_acquire(s);
        }

        /* Если планировщик уже активен и прерывания разрешены — отдаём квант времени */
        if (sched_get_current() != NULL) {
            sched_yield();
        } else {
            __builtin_ia32_pause();
        }
    }

    return true;
}

void kp_sem_signal(kp_semaphore_t *s) {
    if (!s) return;
    __atomic_fetch_add(&s->count, 1, __ATOMIC_RELEASE);
}