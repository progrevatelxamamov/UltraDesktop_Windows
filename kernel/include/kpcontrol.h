#ifndef KPCONTROL_H
#define KPCONTROL_H

#include <stdint.h>
#include <stdbool.h>

/* Сентинел «мьютекс свободен». Не должен совпадать ни с одним реальным TID. */
#define KP_MUTEX_UNLOCKED   ((uint64_t)-1)

/* ========================================================================= */
/* Спинлок                                                                   */
/* ========================================================================= */
typedef struct {
    volatile uint32_t locked;
} kp_spinlock_t;

/* ========================================================================= */
/* Семафор (счётный)                                                         */
/* ========================================================================= */
typedef struct {
    volatile int32_t count;
} kp_semaphore_t;

/* ========================================================================= */
/* Рекурсивный мьютекс                                                       */
/* ========================================================================= */
typedef struct {
    kp_semaphore_t   sem;        /* 1 = свободен, 0 = занят              */
    volatile uint64_t owner;     /* TID владельца или KP_MUTEX_UNLOCKED  */
    volatile uint32_t recursion; /* глубина рекурсии                     */
} kp_mutex_t;

/* ========================================================================= */
/* Операции над семафорами                                                   */
/* ========================================================================= */
bool kp_sem_try_acquire(kp_semaphore_t *s);
bool kp_sem_wait(kp_semaphore_t *s, uint16_t timeout_ms);
void kp_sem_signal(kp_semaphore_t *s);

/* ========================================================================= */
/* Утилиты (inline)                                                          */
/* ========================================================================= */

/* Сохранить RFLAGS и запретить прерывания. Возвращает сохранённые флаги. */
static inline uint64_t kp_irq_save_disable(void) {
    uint64_t flags;
    __asm__ volatile(
        "pushfq\n\t"
        "pop %0\n\t"
        "cli\n\t"
        : "=r"(flags)
        :
        : "memory", "cc"
    );
    return flags;
}

/* Восстановить RFLAGS (в частности, IF). */
static inline void kp_irq_restore(uint64_t flags) {
    __asm__ volatile(
        "push %0\n\t"
        "popfq\n\t"
        :
        : "r"(flags)
        : "memory", "cc"
    );
}

#endif /* KPCONTROL_H */