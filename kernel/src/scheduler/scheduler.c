#include <scheduler/scheduler.h>
#include <scheduler/xarray.h>
#include <mm/malloc.h>
#include <memory.h>
#include <klog.h>
#include <cpu/timers/pit.h>
#include <services/irqservice.h>
#include <process/process.h>
#include <mm/vmm.h>
#include <cpu/msr.h>
#include <cpu/gdt.h>
#include <stb.h>

extern void kernel_thread_entry_trampoline(void);

static xarray_t g_threads;
static uint64_t g_next_tid = 1;

thread_t *g_current_thread = NULL;
uint64_t  g_switch_rsp     = 0;
uint64_t  g_syscall_rsp_current = 0;

static uint64_t g_kernel_cr3 = 0;
static uint8_t  g_boot_syscall_stack[16384] __attribute__((aligned(16)));

static void sched_apply_thread_context(thread_t *t)
{
    uint64_t kstack_top;
    if (t && t->kstack)
        kstack_top = (uint64_t)t->kstack + t->kstack_size;
    else
        kstack_top = (uint64_t)(g_boot_syscall_stack + sizeof(g_boot_syscall_stack));
    gdt_set_rsp0(kstack_top);
    g_syscall_rsp_current = kstack_top;
    if (!t)
        return;
    uint64_t cr3 = g_kernel_cr3;
    if (t->process)
        cr3 = t->process->pml4_phys;
    if (cr3 && read_cr3() != cr3)
        write_cr3(cr3);
    wrmsr(MSR_FS_BASE, t->fs_base);
    if (t->process)
        /* В ядре активен GS ядра; пользовательский GS хранится в KERNEL_GS_BASE
           и переключается swapgs при входе/выходе (syscall и прерывания). */
        wrmsr(MSR_KERNEL_GS_BASE, t->gs_base);
}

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
            if (t == g_current_thread)
                t->state = THREAD_STATE_RUNNING;
            else {
                t->state = THREAD_STATE_READY;
                ready_push(t);
            }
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
    g_kernel_cr3 = read_cr3();
    g_syscall_rsp_current =
        (uint64_t)(g_boot_syscall_stack + sizeof(g_boot_syscall_stack));
    gdt_set_rsp0(g_syscall_rsp_current);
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

static uint64_t g_acct_last_ns;

/* Idle и loadavg. Idle - время, когда готовых потоков нет и выполняется
 * загрузочный поток (g_boot_thread). Loadavg - как в Linux: шаг 5 с,
 * 11 бит дроби, экспоненты 1/5/15 минут. */
static uint64_t g_idle_ns;
static thread_t *g_boot_thread;
static uint64_t g_load[3];
static uint64_t g_load_next_ns;
static uint32_t g_nr_running_last;
#define SCHED_LOAD_FSHIFT 11
#define SCHED_LOAD_FIXED1 (1ULL << SCHED_LOAD_FSHIFT)
static const uint64_t g_load_exp[3] = { 1884, 2014, 2037 };

static void sched_loadavg_tick(uint64_t now) {
    uint32_t n = 0;
    if (g_load_next_ns == 0) {
        g_load_next_ns = now + 5000000000ULL;
        return;
    }
    if (now < g_load_next_ns)
        return;
    g_load_next_ns = now + 5000000000ULL;
    for (thread_t *t = g_ready_head; t; t = t->ready_next) n++;
    if (g_current_thread && g_current_thread != g_boot_thread &&
        g_current_thread->state == THREAD_STATE_RUNNING)
        n++;
    g_nr_running_last = n;
    for (int i = 0; i < 3; i++) {
        uint64_t active = (uint64_t)n * SCHED_LOAD_FIXED1;
        g_load[i] = (g_load[i] * g_load_exp[i] +
                     active * (SCHED_LOAD_FIXED1 - g_load_exp[i])) >> SCHED_LOAD_FSHIFT;
    }
}

uint64_t sched_get_idle_ns(void) {
    return g_idle_ns;
}

void sched_get_loadavg(uint64_t out[3], uint32_t *running) {
    if (out) {
        out[0] = g_load[0];
        out[1] = g_load[1];
        out[2] = g_load[2];
    }
    if (running)
        *running = g_nr_running_last;
}

void sched_tick(struct interrupt_frame *frame) {
    g_tick_count++;

    /* Учёт CPU-времени процесса и idle: прошедшее с прошлого тика время. */
    uint64_t now = sched_get_time_ns();
    {
        uint64_t d = now - g_acct_last_ns;
        g_acct_last_ns = now;
        if (g_acct_last_ns && d < 1000000000ULL && g_current_thread) {
            if (g_current_thread->process)
                g_current_thread->process->cpu_ns += d;
            else if (g_current_thread == g_boot_thread && !g_ready_head)
                g_idle_ns += d;
        }
    }
    sched_loadavg_tick(now);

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
        g_boot_thread = cur;
        sched_apply_thread_context(cur);
    } else {
        cur->frame = frame;
        cur->saved_rsp = (uint64_t)frame;
    }

    /* Разбудить спящих */
    sleep_wake_expired(sched_get_time_ns());

    /* Сигналы: доставка в прерванный user-контекст (sys_signals.c).
       Вызываем раньше переключений: фатальный сигнал ставит cur в DEAD,
       доставка обработчика переписывает frame - оба увидит код ниже. */
    if (cur->process)
        signal_tick_hook(cur, frame); /* внутри: expires + cs==user */

    /* Остановленный процесс (SIGTSTP и т.п.): поток не должен бежать. */
    if (cur->process && cur->process->stopped &&
        cur->state == THREAD_STATE_RUNNING)
        cur->state = THREAD_STATE_BLOCKED;

    if (cur->process && !cur->process_detached &&
        cur->state == THREAD_STATE_DEAD) {
        process_on_thread_exit(cur);
        cur->process_detached = true;
    }
    process_reap_zombies();

    /* Текущий заблокирован (futex/epoll) или спит — отдать CPU готовому,
       иначе ждущий поток держал бы процессор в hlt-петле (futex WAIT). */
    if (cur->state == THREAD_STATE_BLOCKED ||
        cur->state == THREAD_STATE_SLEEPING) {
        thread_t *next = ready_pop();
        if (next && next != cur) {
            next->state = THREAD_STATE_RUNNING;
            next->time_slice = DEFAULT_TIME_SLICE;
            g_current_thread = next;
            g_switch_rsp = next->saved_rsp;
            sched_apply_thread_context(next);
        }
        return;
    }

    /* Если текущий умер — переключаемся на готового, не тратя slice */
    if (cur->state == THREAD_STATE_DEAD) {
        thread_t *next = ready_pop();
        if (next) {
            next->state = THREAD_STATE_RUNNING;
            next->time_slice = DEFAULT_TIME_SLICE;
            g_current_thread = next;
            g_switch_rsp = next->saved_rsp;
            sched_apply_thread_context(next);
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
            sched_apply_thread_context(next);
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

    while (cur->state == THREAD_STATE_SLEEPING) {
        __asm__ volatile("sti");
        __asm__ volatile("hlt");
        __asm__ volatile("cli");
    }
}

void sched_yield(void) {
    /* Простейший yield — дождаться тика. Прерывания разрешаем явно: при
       IF=0 одиночный hlt не проснётся и поток (вместе с шеллом) встанет
       навсегда, как в зависаниях ls / и gpu second yes. */
    __asm__ volatile("sti\n\thlt\n\tcli" ::: "memory");
}

/* Блокировка текущего потока до sched_wake_thread (futex). Тик отдаёт CPU
   готовому, пока состояние BLOCKED; пробуждённый возвращается сюда. */
void sched_block_current(void) {
    thread_t *cur = g_current_thread;
    if (!cur)
        return;
    cur->state = THREAD_STATE_BLOCKED;
    while (cur->state == THREAD_STATE_BLOCKED) {
        __asm__ volatile("sti");
        __asm__ volatile("hlt");
        __asm__ volatile("cli");
    }
}

void sched_wake_thread(thread_t *t) {
    if (!t || t->state != THREAD_STATE_BLOCKED)
        return;
    t->state = THREAD_STATE_READY;
    ready_push(t);
}

void sched_wake_process_threads(struct process *p)
{
    if (!p)
        return;
    thread_t *cur = g_current_thread;
    for (uint64_t tid = 1; tid < g_next_tid; tid++) {
        thread_t *t = (thread_t *)xarray_get(&g_threads, tid);
        if (!t || t == cur || t->process != p)
            continue;
        if (t->state == THREAD_STATE_BLOCKED)
            sched_wake_thread(t);
    }
}

/* Как sched_block_current, но с дедлайном futex WAIT: возвращает true,
   если разбудили (состояние сменили снаружи), false по таймауту. */
bool sched_block_current_until(uint64_t deadline_ns) {
    thread_t *cur = g_current_thread;
    if (!cur)
        return true;
    cur->state = THREAD_STATE_BLOCKED;
    while (cur->state == THREAD_STATE_BLOCKED &&
           sched_get_time_ns() < deadline_ns) {
        __asm__ volatile("sti");
        __asm__ volatile("hlt");
        __asm__ volatile("cli");
    }
    if (cur->state == THREAD_STATE_BLOCKED) {
        cur->state = THREAD_STATE_RUNNING; /* таймаут: мы сами выходим */
        return false;
    }
    return true;
}

/* exit_group: убить все потоки процесса, кроме текущего (он сам умрёт
   через sched_terminate_current у вызывающего). */
void sched_terminate_process_threads(struct process *p) {
    if (!p)
        return;
    thread_t *cur = g_current_thread;
    for (uint64_t tid = 1; tid < g_next_tid; tid++) {
        thread_t *t = (thread_t *)xarray_get(&g_threads, tid);
        if (!t || t == cur || t->process != p)
            continue;
        if (t->state == THREAD_STATE_BLOCKED)
            ready_remove(t);
        else if (t->state == THREAD_STATE_SLEEPING) {
            /* снять со sleep-очереди */
            thread_t **pp = &g_sleep_head;
            while (*pp && *pp != t)
                pp = &(*pp)->sleep_next;
            if (*pp)
                *pp = t->sleep_next;
            t->sleep_next = NULL;
        } else if (t->state == THREAD_STATE_READY) {
            ready_remove(t);
        }
        t->state = THREAD_STATE_DEAD;
        t->process_detached = true; /* on_thread_exit уже не нужен: процесс умирает целиком */
        if (p->thread_count > 0)
            p->thread_count--;
    }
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

uint64_t sched_spawn_user(struct process *proc, uint64_t entry, uint64_t user_rsp,
                          uint64_t fs_base) {
    if (!proc || !entry)
        return 0;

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
    t->priority = 0;
    t->is_kernel_thread = false;
    t->is_userspace = true;
    t->process = proc;
    t->fs_base = fs_base;
    t->gs_base = 0;

    uint64_t kstack_top = (uint64_t)t->kstack + KSTACK_SIZE;
    struct interrupt_frame *f =
        (struct interrupt_frame *)(kstack_top - sizeof(struct interrupt_frame));

    memset(f, 0, sizeof(*f));
    f->rip    = entry;
    f->cs     = 0x1B;
    f->rflags = 0x202;
    f->rsp    = user_rsp;
    f->ss     = 0x23;

    t->frame     = f;
    t->saved_rsp = (uint64_t)f;

    proc->thread_count++;

    xarray_set(&g_threads, t->tid, t);
    ready_push(t);

    return t->tid;
}

/* Завершение текущего потока из обработчика исключения (idt.c).
   В отличие от sched_terminate_current не уходит в hlt-петлю с IF=0:
   выбирает готовый поток, ставит g_switch_rsp и возвращается, а заглушка
   idttable.asm переключит стек. Если готовых нет - ждём тиков с IF=1:
   sched_tick видит DEAD, будит родителя и переключается сам. */
void sched_terminate_from_irq(void) {
    thread_t *cur = g_current_thread;
    if (cur)
        cur->state = THREAD_STATE_DEAD;
    for (;;) {
        thread_t *next = ready_pop();
        if (next && next != cur) {
            next->state = THREAD_STATE_RUNNING;
            next->time_slice = DEFAULT_TIME_SLICE;
            g_current_thread = next;
            g_switch_rsp = next->saved_rsp;
            sched_apply_thread_context(next);
            return;
        }
        __asm__ volatile("sti\n\thlt\n\tcli" ::: "memory");
    }
}

void sched_terminate_current(void) {
    thread_t *cur = g_current_thread;
    if (cur)
        cur->state = THREAD_STATE_DEAD;

    thread_t *next = ready_pop();
    if (next && next != cur) {
        next->state = THREAD_STATE_RUNNING;
        next->time_slice = DEFAULT_TIME_SLICE;
        g_current_thread = next;
        g_switch_rsp = next->saved_rsp;
        sched_apply_thread_context(next);
    }

    for (;;) __asm__ volatile("hlt");
}
