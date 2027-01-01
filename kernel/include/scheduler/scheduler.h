#ifndef SCHEDULER_H
#define SCHEDULER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <kpcontrol.h>
#include <cpu/idt.h>

#define KSTACK_SIZE         16384
#define DEFAULT_TIME_SLICE  5      /* тиков */
#define SCHED_MAX_THREADS   4096

typedef enum {
    THREAD_STATE_READY = 0,
    THREAD_STATE_RUNNING,
    THREAD_STATE_BLOCKED,
    THREAD_STATE_SLEEPING,
    THREAD_STATE_DEAD,
} thread_state_t;

typedef struct thread_struct thread_t;
struct process;

struct thread_struct {
    uint64_t tid;
    uint64_t process_parent_id;

    uint64_t saved_rsp;
    struct interrupt_frame *frame;

    void    *kstack;
    uint64_t kstack_size;
    bool     owns_kstack;

    thread_state_t state;
    uint64_t       wakeup_time_ns;

    uint32_t time_slice;
    uint32_t priority;

    void (*kernel_fn)(void *);
    void  *kernel_arg;
    bool   is_kernel_thread;
    bool   is_userspace;

    struct process *process;
    uint64_t       fs_base;
    uint64_t       gs_base;
    uint64_t       clear_tid_addr; /* CLONE_CHILD_CLEARTID / set_tid_address */
    uint64_t       sig_blocked;    /* маска заблокированных сигналов потока */
    uint64_t       rseq_addr;      /* rseq(): область restartable sequences */
    uint32_t       rseq_len;
    uint32_t       rseq_flags;
    uint64_t       affinity;       /* sched_setaffinity: 0 = все CPU */
    uint64_t       robust_head;    /* set_robust_list: голова списка */
    bool           process_detached;
    uint64_t       saved_regs[17]; /* снимок syscall_regs (ptrace GETREGS) */
    bool           regs_dirty;     /* SETREGS изменил saved_regs: применить на входе */
    bool           ptrace_syscall; /* PTRACE_SYSCALL: стоп на входе/выходе сисколла */
    uint64_t       last_syscall_nr;
    uint32_t       ptrace_options; /* PTRACE_SETOPTIONS (bit0 = TRACESYSGOOD) */
    bool           ptrace_singlestep; /* PTRACE_SINGLESTEP: выставлен TF, ждём #DB */
    bool           restart_pending;   /* SA_RESTART: перезапуск сисколла после sigreturn */
    uint64_t       restart_nr;
    uint64_t       ns_tid;         /* tid в pid-namespace процесса (0 = как глобальный) */

    thread_t *ready_next;
    thread_t *ready_prev;

    thread_t *sleep_next;
};

extern thread_t *g_current_thread;
extern uint64_t  g_switch_rsp;
extern uint64_t  g_syscall_rsp_current;

void sched_init(void);
void sched_tick(struct interrupt_frame *frame);

uint64_t sched_spawn(void (*fn)(void *), void *arg, uint32_t priority);

uint64_t sched_spawn_user(struct process *proc, uint64_t entry, uint64_t user_rsp,
                          uint64_t fs_base);
void sched_terminate_current(void);
void sched_terminate_from_irq(void);

void sched_sleep_ms(uint64_t ms);
void sched_block_current(void);
bool sched_block_current_until(uint64_t deadline_ns);
void sched_wake_thread(thread_t *t);
void sched_wake_process_threads(struct process *p);
/* sys_signals.c: если потоку из user-режима пора доставить сигнал,
   переписывает его interrupt_frame (вызывается из sched_tick). */
void signal_tick_hook(thread_t *cur, struct interrupt_frame *frame);
void sched_terminate_process_threads(struct process *p);

void sched_yield(void);

void sched_thread_exit(void) __attribute__((noreturn));

thread_t *sched_get_current(void);
thread_t *sched_get_by_tid(uint64_t tid);
size_t    sched_get_thread_count(void);

uint64_t sched_get_time_ns(void);
/* Время простоя (нс): готовых потоков нет, работает загрузочный поток. */
uint64_t sched_get_idle_ns(void);
/* Loadavg 1/5/15 мин в формате Linux (11 бит дроби); out и running - необязательны. */
void sched_get_loadavg(uint64_t out[3], uint32_t *running);

#endif