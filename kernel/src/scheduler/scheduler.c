#include <scheduler/scheduler.h>
#include <scheduler/xarray.h>
#include <mm/malloc.h>
#include <memory.h>
#include <klog.h>
#include <cpu/timers/pit.h>
#include <services/irqservice.h>
#include <stb.h>

extern void kernel_thread_entry_trampoline(void);

static xarray_t g_threads;
static uint64_t g_next_tid = 1;

thread_t *g_current_thread = NULL;
uint64_t  g_switch_rsp     = 0;

static thread_t *g_ready_head = NULL;
static thread_t *g_ready_tail = NULL;
static thread_t *g_sleep_head = NULL;

static uint64_t g_tick_count = 0;

__attribute__((weak))
uint64_t sched_get_time_ns(void) {
    return irqservice_get_time_ns();
}

/* ------------------------------------------------------------------------- */
/* Ready-очередь                                                              */
/* ------------------------------------------------------------------------- */

static void ready_push(thread_t *t) {
    t->ready_next = NULL;
    t->ready_prev = g_ready_tail;
    if (g_ready_tail) g_ready_tail->ready_next = t;
    else              g_ready_head = t;
    g_ready_tail = t;
}

static thread_t *ready_pop(void) {
    thread_t *t = g_ready_head;
    if (!t) return NULL;
    g_ready_head = t->ready_next;
    if (g_ready_head) g_ready_head->ready_prev = NULL;
    else              g_ready_tail = NULL;
    t->ready_next = t->ready_prev = NULL;
    return t;
}

static void ready_remove(thread_t *t) {
    if (t->ready_prev) t->ready_prev->ready_next = t->ready_next;
    else               g_ready_head = t->ready_next;
    if (t->ready_next) t->ready_next->ready_prev = t->ready_prev;
    else               g_ready_tail = t->ready_prev;
    t->ready_next = t->ready_prev = NULL;
}

/* ------------------------------------------------------------------------- */
/* Sleep-очередь (простой несортированный список)                             */
/* ------------------------------------------------------------------------- */

static void sleep_push(thread_t *t) {
    t->sleep_next = g_sleep_head;
    g_sleep_head  = t;
}

static void sleep_wake_expired(uint64_t now_ns) {
    thread_t **pp = &g_sleep_head;
    while (*pp) {
        thread_t *t = *pp;
        if (t->wakeup_time_ns <= now_ns) {
            *pp = t->sleep_next;
            t->sleep_next = NULL;
            t->state = THREAD_STATE_READY;
            ready_push(t);
        } else {
            pp = &t->sleep_next;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Init                                                                       */
/* ------------------------------------------------------------------------- */

void sched_init(void) {
    xarray_init(&g_threads);
    g_next_tid = 1;
    g_current_thread = NULL;
    g_switch_rsp     = 0;
    g_ready_head = g_ready_tail = NULL;
    g_sleep_head = NULL;
    g_tick_count = 0;
}

/* ------------------------------------------------------------------------- */
/* Spawn                                                                      */
/* ------------------------------------------------------------------------- */

uint64_t sched_spawn(void (*fn)(void *), void *arg, uint32_t priority) {
    if (!fn) return 0;

    thread_t *t = (thread_t *)malloc(sizeof(thread_t));
    if (!t) return 0;
    memset(t, 0, sizeof(*t));

    t->kstack = malloc(KSTACK_SIZE);
    if (!t->kstack) { free(t); return 0; }
    t->kstack_size = KSTACK_SIZE;
    t->owns_kstack = true;

    t->tid = g_next_tid++;
    t->state = THREAD_STATE_READY;
    t->time_slice = DEFAULT_TIME_SLICE;
    t->priority = priority;
    t->kernel_fn = fn;
    t->kernel_arg = arg;
    t->is_kernel_thread = true;
    t->is_userspace = false;

    /* Фабрикуем кадр в верхушке kstack */
    uint64_t kstack_top = (uint64_t)t->kstack + KSTACK_SIZE;
    struct interrupt_frame *f =
        (struct interrupt_frame *)(kstack_top - sizeof(struct interrupt_frame));

    memset(f, 0, sizeof(*f));
    f->rip    = (uint64_t)kernel_thread_entry_trampoline;
    f->cs     = 0x08;          /* kernel code */
    f->rflags = 0x202;         /* IF=1 */
    f->rsp    = kstack_top;    /* для ring3-кадра; для ring0 не используется */
    f->ss     = 0x10;          /* kernel data */
    f->r12    = (uint64_t)fn;  /* trampoline заберёт отсюда */
    f->r13    = (uint64_t)arg;

    t->frame     = f;
    t->saved_rsp = (uint64_t)f;

    xarray_set(&g_threads, t->tid, t);
    ready_push(t);

    return t->tid;
}

/* ------------------------------------------------------------------------- */
/* Tick                                                                       */
/* ------------------------------------------------------------------------- */

void sched_tick(struct interrupt_frame *frame) {
    g_tick_count++;

    thread_t *cur = g_current_thread;

    /* Первый тик: захватываем текущий boot-контекст как «idle-поток». */
    if (!cur) {
        cur = (thread_t *)malloc(sizeof(thread_t));
        if (!cur) return;
        memset(cur, 0, sizeof(*cur));
        cur->tid = g_next_tid++;
        cur->kstack = NULL;
        cur->kstack_size = 0;
        cur->owns_kstack = false;
        cur->state = THREAD_STATE_RUNNING;
        cur->time_slice = DEFAULT_TIME_SLICE;
        cur->is_kernel_thread = true;
        cur->frame = frame;
        cur->saved_rsp = (uint64_t)frame;
        xarray_set(&g_threads, cur->tid, cur);
        g_current_thread = cur;
    } else {
        cur->frame = frame;
        cur->saved_rsp = (uint64_t)frame;
    }

    /* Разбудить спящих */
    sleep_wake_expired(sched_get_time_ns());

    /* Если текущий умер — переключаемся на готового, не тратя slice */
    if (cur->state == THREAD_STATE_DEAD) {
        thread_t *next = ready_pop();
        if (next) {
            next->state = THREAD_STATE_RUNNING;
            next->time_slice = DEFAULT_TIME_SLICE;
            g_current_thread = next;
            g_switch_rsp = next->saved_rsp;
        }
        return;
    }

    /* Обычное вытеснение по slice */
    if (cur->time_slice > 0)
        cur->time_slice--;

    if (cur->time_slice == 0 && cur->state == THREAD_STATE_RUNNING) {
        thread_t *next = ready_pop();
        if (next) {
            cur->state = THREAD_STATE_READY;
            ready_push(cur);

            next->state = THREAD_STATE_RUNNING;
            next->time_slice = DEFAULT_TIME_SLICE;
            g_current_thread = next;
            g_switch_rsp = next->saved_rsp;
        } else {
            /* Больше некому — продлеваем slice */
            cur->time_slice = DEFAULT_TIME_SLICE;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Sleep / yield / exit                                                       */
/* ------------------------------------------------------------------------- */

void sched_sleep_ms(uint64_t ms) {
    thread_t *cur = g_current_thread;
    if (!cur) return;

    cur->wakeup_time_ns = sched_get_time_ns() + ms * 1000000ULL;
    cur->state = THREAD_STATE_SLEEPING;
    sleep_push(cur);

    /* Ждём, пока тик нас не разбудит и не переключит */
    for (;;) __asm__ volatile("hlt");
}

void sched_yield(void) {
    /* Простейший yield — дождаться тика. */
    __asm__ volatile("hlt");
}

void sched_thread_exit(void) {
    thread_t *cur = g_current_thread;
    if (cur) cur->state = THREAD_STATE_DEAD;

    /* Ждём следующего тика — там нас переключат */
    for (;;) __asm__ volatile("hlt");
}

/* ------------------------------------------------------------------------- */
/* Lookup                                                                     */
/* ------------------------------------------------------------------------- */

thread_t *sched_get_current(void) { return g_current_thread; }

thread_t *sched_get_by_tid(uint64_t tid) {
    return (thread_t *)xarray_get(&g_threads, tid);
}

size_t sched_get_thread_count(void) { return xarray_count(&g_threads); }