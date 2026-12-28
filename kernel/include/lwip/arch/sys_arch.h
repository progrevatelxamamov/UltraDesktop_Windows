#ifndef LWIP_ARCH_SYS_ARCH_H
#define LWIP_ARCH_SYS_ARCH_H

#include <stdint.h>
#include <stdbool.h>
#include <kpcontrol.h>
#include <lwip/err.h>

typedef uint64_t sys_prot_t;

static inline sys_prot_t sys_arch_protect(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static inline void sys_arch_unprotect(sys_prot_t pval) {
    if (pval & (1ULL << 9)) {
        __asm__ volatile("sti" ::: "memory");
    }
}

typedef void *sys_thread_t;

#define SYS_SEM_NULL   NULL
#define SYS_MBOX_NULL  NULL
#define SYS_MUTEX_NULL NULL

/* Типы lwIP */
typedef uint32_t u32_t;

/* Структура системного мьютекса */
struct sys_mutex_s {
    kp_semaphore_t sem;
    bool valid;
};
typedef struct sys_mutex_s* sys_mutex_t;

#define sys_mutex_valid(m)          (((m) != NULL) && (*(m) != NULL) && ((*(m))->valid))
#define sys_mutex_set_invalid(m)    do { if ((m) != NULL) { *(m) = NULL; } } while(0)

/* Структура системного семафора */
struct sys_sem_s {
    kp_semaphore_t sem;
    bool valid;
};
typedef struct sys_sem_s* sys_sem_t;

#define sys_sem_valid(s)            (((s) != NULL) && (*(s) != NULL) && ((*(s))->valid))
#define sys_sem_set_invalid(s)      do { if ((s) != NULL) { *(s) = NULL; } } while(0)

/* Структура почтового ящика (Mailbox) */
#define SYS_MBOX_MAX_MSG 32

struct sys_mbox_s {
    void *msgs[SYS_MBOX_MAX_MSG];
    uint16_t head;
    uint16_t tail;
    uint16_t count;
    uint16_t size;
    kp_spinlock_t lock;
    kp_semaphore_t sem_read;
    bool valid;
};
typedef struct sys_mbox_s* sys_mbox_t;

#define sys_mbox_valid(mb)          (((mb) != NULL) && (*(mb) != NULL) && ((*(mb))->valid))
#define sys_mbox_set_invalid(mb)    do { if ((mb) != NULL) { *(mb) = NULL; } } while(0)

/* Сигнатуры lwIP API */
void sys_init(void);
u32_t sys_now(void);

err_t sys_mutex_new(sys_mutex_t *mutex);
void  sys_mutex_lock(sys_mutex_t *mutex);
void  sys_mutex_unlock(sys_mutex_t *mutex);
void  sys_mutex_free(sys_mutex_t *mutex);

err_t sys_sem_new(sys_sem_t *sem, uint8_t count);
void  sys_sem_signal(sys_sem_t *sem);
u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout);
void  sys_sem_free(sys_sem_t *sem);

err_t sys_mbox_new(sys_mbox_t *mbox, int size);
err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg);
void  sys_mbox_post(sys_mbox_t *mbox, void *msg);
u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout);
u32_t sys_arch_mbox_tryfetch(sys_mbox_t *mbox, void **msg);
void  sys_mbox_free(sys_mbox_t *mbox);


#endif /* LWIP_ARCH_SYS_ARCH_H */