#include "lwip/arch/sys_arch.h"
#include "lwip/sys.h"
#include <services/globaltimeservice.h>
#include <stb.h>

#define MAX_SYS_MUTEXES 64
#define MAX_SYS_SEMS    64
#define MAX_SYS_MBOXES  32

static struct sys_mutex_s s_mutex_pool[MAX_SYS_MUTEXES];
static struct sys_sem_s   s_sem_pool[MAX_SYS_SEMS];
static struct sys_mbox_s  s_mbox_pool[MAX_SYS_MBOXES];

/* Инициализация подсистемы */
void sys_init(void) {
    for (int i = 0; i < MAX_SYS_MUTEXES; i++) s_mutex_pool[i].valid = false;
    for (int i = 0; i < MAX_SYS_SEMS; i++)    s_sem_pool[i].valid = false;
    for (int i = 0; i < MAX_SYS_MBOXES; i++)  s_mbox_pool[i].valid = false;

    kprintf(0, "[lwip:sys_arch] OSAL abstraction layer initialized.\n\r");
}

/* Монотонное время для таймаутов lwIP */
u32_t sys_now(void) {
    return (u32_t)time_get_uptime_ms();
}

/* ========================================================================= */
/*                                МЬЮТЕКСЫ                                   */
/* ========================================================================= */

err_t sys_mutex_new(sys_mutex_t *mutex) {
    if (!mutex) return ERR_VAL;

    uint64_t flags = kp_irq_save_disable();
    for (int i = 0; i < MAX_SYS_MUTEXES; i++) {
        if (!s_mutex_pool[i].valid) {
            s_mutex_pool[i].sem.count = 1; /* 1 = свободен */
            s_mutex_pool[i].valid = true;
            *mutex = &s_mutex_pool[i];
            kp_irq_restore(flags);
            return ERR_OK;
        }
    }
    kp_irq_restore(flags);
    return ERR_MEM;
}

void sys_mutex_lock(sys_mutex_t *mutex) {
    if (!mutex || !(*mutex) || !(*mutex)->valid) return;
    /* 0 = ждать бесконечно до захвата */
    kp_sem_wait(&((*mutex)->sem), 0);
}

void sys_mutex_unlock(sys_mutex_t *mutex) {
    if (!mutex || !(*mutex) || !(*mutex)->valid) return;
    kp_sem_signal(&((*mutex)->sem));
}

void sys_mutex_free(sys_mutex_t *mutex) {
    if (!mutex || !(*mutex)) return;
    uint64_t flags = kp_irq_save_disable();
    (*mutex)->valid = false;
    *mutex = NULL;
    kp_irq_restore(flags);
}

/* ========================================================================= */
/*                                СЕМАФОРЫ                                   */
/* ========================================================================= */

err_t sys_sem_new(sys_sem_t *sem, uint8_t count) {
    if (!sem) return ERR_VAL;

    uint64_t flags = kp_irq_save_disable();
    for (int i = 0; i < MAX_SYS_SEMS; i++) {
        if (!s_sem_pool[i].valid) {
            s_sem_pool[i].sem.count = count;
            s_sem_pool[i].valid = true;
            *sem = &s_sem_pool[i];
            kp_irq_restore(flags);
            return ERR_OK;
        }
    }
    kp_irq_restore(flags);
    return ERR_MEM;
}

void sys_sem_signal(sys_sem_t *sem) {
    if (!sem || !(*sem) || !(*sem)->valid) return;
    kp_sem_signal(&((*sem)->sem));
}

u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout) {
    if (!sem || !(*sem) || !(*sem)->valid) return SYS_ARCH_TIMEOUT;

    uint32_t start = sys_now();
    bool acquired = kp_sem_wait(&((*sem)->sem), (uint16_t)timeout);

    if (!acquired) {
        return SYS_ARCH_TIMEOUT;
    }

    uint32_t elapsed = sys_now() - start;
    return elapsed ? elapsed : 1;
}

void sys_sem_free(sys_sem_t *sem) {
    if (!sem || !(*sem)) return;
    uint64_t flags = kp_irq_save_disable();
    (*sem)->valid = false;
    *sem = NULL;
    kp_irq_restore(flags);
}

/* ========================================================================= */
/*                           ПОЧТОВЫЕ ЯЩИКИ (MBOX)                           */
/* ========================================================================= */

err_t sys_mbox_new(sys_mbox_t *mbox, int size) {
    if (!mbox) return ERR_VAL;

    uint64_t flags = kp_irq_save_disable();
    for (int i = 0; i < MAX_SYS_MBOXES; i++) {
        if (!s_mbox_pool[i].valid) {
            struct sys_mbox_s *m = &s_mbox_pool[i];
            m->head = 0;
            m->tail = 0;
            m->count = 0;
            m->size = (size > 0 && size <= SYS_MBOX_MAX_MSG) ? (uint16_t)size : SYS_MBOX_MAX_MSG;
            m->lock.locked = 0;
            m->sem_read.count = 0;
            m->valid = true;

            *mbox = m;
            kp_irq_restore(flags);
            return ERR_OK;
        }
    }
    kp_irq_restore(flags);
    return ERR_MEM;
}

/* Неблокирующая отправка сообщения в ящик */
err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg) {
    if (!mbox || !(*mbox) || !(*mbox)->valid) {
        return ERR_VAL;
    }

    struct sys_mbox_s *m = *mbox;
    uint64_t flags = kp_irq_save_disable();

    if (m->count >= m->size) {
        /* Очередь переполнена */
        kp_irq_restore(flags);
        return ERR_MEM;
    }

    m->msgs[m->head] = msg;
    m->head = (m->head + 1) % m->size;
    m->count++;

    kp_irq_restore(flags);

    /* Будим ожидающего читателя */
    kp_sem_signal(&m->sem_read);
    return ERR_OK;
}

void sys_mbox_post(sys_mbox_t *mbox, void *msg) {
    while (sys_mbox_trypost(mbox, msg) != ERR_OK) {
        /* Если ящик полон, ждем перед повтором */
        kp_sem_wait(&((*mbox)->sem_read), 1);
    }
}

u32_t sys_arch_mbox_tryfetch(sys_mbox_t *mbox, void **msg) {
    if (!mbox || !(*mbox) || !(*mbox)->valid) return SYS_MBOX_EMPTY;

    struct sys_mbox_s *m = *mbox;
    uint64_t flags = kp_irq_save_disable();

    if (m->count == 0) {
        kp_irq_restore(flags);
        return SYS_MBOX_EMPTY;
    }

    if (msg) {
        *msg = m->msgs[m->tail];
    }
    m->tail = (m->tail + 1) % m->size;
    m->count--;

    /* Уменьшаем счетчик семафора синхронно с забором элемента */
    kp_sem_try_acquire(&m->sem_read);

    kp_irq_restore(flags);
    return 0;
}

u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout) {
    if (!mbox || !(*mbox) || !(*mbox)->valid) return SYS_ARCH_TIMEOUT;

    struct sys_mbox_s *m = *mbox;
    uint32_t start = sys_now();

    /* Ждем появления сообщения по семафору */
    if (!kp_sem_wait(&m->sem_read, (uint16_t)timeout)) {
        return SYS_ARCH_TIMEOUT;
    }

    uint64_t flags = kp_irq_save_disable();
    if (m->count > 0) {
        if (msg) {
            *msg = m->msgs[m->tail];
        }
        m->tail = (m->tail + 1) % m->size;
        m->count--;
    }
    kp_irq_restore(flags);

    uint32_t elapsed = sys_now() - start;
    return elapsed ? elapsed : 1;
}

void sys_mbox_free(sys_mbox_t *mbox) {
    if (!mbox || !(*mbox)) return;
    uint64_t flags = kp_irq_save_disable();
    (*mbox)->valid = false;
    *mbox = NULL;
    kp_irq_restore(flags);
}