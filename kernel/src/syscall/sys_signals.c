/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - подсистема сигналов (Linux x86-64 ABI):
 * rt_sigaction/rt_sigprocmask/rt_sigreturn/rt_sigpending/rt_sigsuspend/
 * rt_sigtimedwait/rt_sigqueueinfo, kill/tkill/tgkill, sigaltstack.
 * Доставка: на выходе из сисколла (syscall_regs) и по тику планировщика
 * в прерванный user-контекст (interrupt_frame). Кадр - настоящий
 * rt_sigframe: [rsp]=restorer, siginfo (128Б), ucontext с greg-ами в
 * Linux-порядке. Маска блокировки - на потоке, pending - на процессе,
 * диспозиции - на процессе. SA_RESTART поддержан для read/write семьи:
 * номер прерванного сисколла запоминается в потоке и rt_sigreturn
 * перематывает RIP на инструкцию syscall.
 */
#include <syscall/syscall.h>
#include <process/process.h>
#include <scheduler/scheduler.h>
#include <string.h>
#include <errno.h>

extern void extra_timers_tick(thread_t *cur);

#define SIG_BLOCK_L   0
#define SIG_UNBLOCK_L 1
#define SIG_SETMASK_L 2

#define SA_NOCLDSTOP_L  0x00000001u
#define SA_SIGINFO_L    0x00000004u
#define SA_ONSTACK_L    0x08000000u
#define SA_RESTART_L    0x10000000u
#define SA_NODEFER_L    0x40000000u
#define SA_RESETHAND_L  0x80000000u

/* Действия по умолчанию: 0 ignore, 1 term, 2 stop, 3 cont, 4 core(term). */
int signal_default_action(int signo)
{
    switch (signo) {
    case 17: /* SIGCHLD */
    case 23: /* SIGURG */
    case 28: /* SIGWINCH */
        return 0;
    case 18: /* SIGCONT */
        return 3;
    case 19: /* SIGSTOP */
    case 20: /* SIGTSTP */
    case 21: /* SIGTTIN */
    case 22: /* SIGTTOU */
        return 2;
    case 3:  /* SIGQUIT */
    case 4:  /* SIGILL */
    case 5:  /* SIGTRAP */
    case 6:  /* SIGABRT */
    case 7:  /* SIGBUS */
    case 8:  /* SIGFPE */
    case 11: /* SIGSEGV */
    case 24: /* SIGXCPU */
    case 25: /* SIGXFSZ */
    case 31: /* SIGSYS */
        return 4;
    default:
        return 1;
    }
}

static uint64_t sig_bit(int signo)
{
    return (signo >= 1 && signo <= 64) ? (1ull << (signo - 1)) : 0;
}

static uint64_t pending_unblocked(thread_t *cur)
{
    uint64_t eff_blocked;
    if (!cur || !cur->process)
        return 0;
    eff_blocked = cur->sig_blocked & ~(sig_bit(9) | sig_bit(19));
    return cur->process->sig_pending & ~eff_blocked;
}

int signal_pending_unblocked(thread_t *cur)
{
    uint64_t pend = pending_unblocked(cur);
    int signo = 1;
    if (!pend)
        return 0;
    while (signo <= 64 && !(pend & sig_bit(signo)))
        signo++;
    return signo <= 64 ? signo : 0;
}

static uint64_t pick_lowest(uint64_t mask)
{
    int s = 1;
    while (s <= 64 && !(mask & sig_bit(s)))
        s++;
    return s <= 64 ? (uint64_t)s : 0;
}

/* --- завершение процесса сигналом --- */

static void mark_exited_by_signal(struct process *p, int signo)
{
    p->exit_signal = signo;
    process_exit(p, 128 + signo);
}

void signal_terminate_process(struct process *p, thread_t *self, int signo)
{
    if (!p)
        return;
    mark_exited_by_signal(p, signo);
    sched_terminate_process_threads(p);
    if (self && self->process == p)
        sched_terminate_current();
}

bool signal_is_fatal_default(struct process *p, int signo)
{
    struct sig_action *a;
    if (!p || signo < 1 || signo > 64)
        return false;
    a = &p->sig_actions[signo];
    if (a->handler != SIG_DFL_HANDLER)
        return false;
    int act = signal_default_action(signo);
    return act == 1 || act == 4;
}

static void apply_default_action(struct process *p, int signo)
{
    switch (signal_default_action(signo)) {
    case 2: /* stop */
        p->stopped = true;
        p->stop_signal = signo;
        p->stop_reported = false;
        break;
    case 3: /* continue */
        p->stopped = false;
        p->stop_reported = false;
        sched_wake_process_threads(p);
        break;
    default:
        break;
    }
}

/* Отправка сигнала процессу (общая часть kill/tkill/tgkill/sigqueue). */
void signal_send_to_process(struct process *target, int signo, int si_code,
                            uint64_t si_value, uint32_t sender_uid,
                            uint32_t sender_pid)
{
    struct sig_action *a;
    thread_t *cur = sched_get_current();
    if (!target || signo < 1 || signo > 64)
        return;
    a = &target->sig_actions[signo];
    if (signo != 9 && signo != 19 && a->handler == SIG_IGN_HANDLER)
        return;
    if (si_code >= 0 || si_code == -1 /* SI_USER */
        || si_code == -2 /* SI_QUEUE */) {
        target->sigq[signo].code = si_code;
        target->sigq[signo].value = si_value;
        target->sigq[signo].pid = sender_pid;
        target->sigq[signo].uid = sender_uid;
    }
    target->sig_pending |= sig_bit(signo);
    if (signo == 18 /* SIGCONT */) {
        target->stopped = false;
        target->stop_reported = false;
    }
    if (signo == 19)
        target->stopped = true;
    /* Разбудить заблокированные потоки жертвы: poll/futex проверят
       pending и вернут -EINTR (или процесс умрёт при доставке). */
    sched_wake_process_threads(target);
    (void)cur;
}

/* Выбор следующего сигнала к обработке в текущем потоке.
   Побочные эффекты: игнорируемые/DFL-ignore сбрасываются, stop/cont
   применяются. Возвращает signo с обработчиком и СНИМАЕТ бит с pending.
   Возвращает 0, если обрабатывать нечего. Фатальный DFL-сигнал:
   from_tick - помечает процесс и поток DEAD (планировщик переключит),
   иначе завершает процесс немедленно (sched_terminate_current). */
static int sig_take_for_delivery(thread_t *cur, bool from_tick)
{
    struct process *p = cur ? cur->process : NULL;
    if (!p)
        return 0;
    for (;;) {
        uint64_t pend = pending_unblocked(cur);
        uint64_t picked = pick_lowest(pend);
        int signo;
        struct sig_action *a;
        if (!picked)
            return 0;
        signo = (int)picked;
        a = &p->sig_actions[signo];
        if (signo != 9 && signo != 19 && a->handler == SIG_IGN_HANDLER) {
            p->sig_pending &= ~sig_bit(signo);
            continue;
        }
        if (a->handler == SIG_DFL_HANDLER) {
            int act = signal_default_action(signo);
            if (act == 1 || act == 4) {
                p->sig_pending &= ~sig_bit(signo);
                mark_exited_by_signal(p, signo);
                sched_terminate_process_threads(p);
                if (from_tick) {
                    cur->state = THREAD_STATE_DEAD;
                    return -1;
                }
                signal_terminate_process(p, cur, signo);
                return -1;
            }
            p->sig_pending &= ~sig_bit(signo);
            apply_default_action(p, signo);
            continue;
        }
        p->sig_pending &= ~sig_bit(signo);
        return signo;
    }
}

/* Проверка для блокирующих циклов (poll/futex/select/epoll/nanosleep):
   1 - есть сигнал с обработчиком (вернуть -EINTR), 0 - нет.
   Фатальный сигнал завершает процесс и не возвращается. */
int signal_interruptible(thread_t *cur)
{
    struct process *p = cur ? cur->process : NULL;
    if (!p)
        return 0;
    for (;;) {
        int signo;
        if (p->stopped) {
            sched_block_current();
            signo = 0;
            continue;
        }
        signo = signal_pending_unblocked(cur);
        if (!signo)
            return 0;
        struct sig_action *a = &p->sig_actions[signo];
        if (signo != 9 && signo != 19 && a->handler == SIG_IGN_HANDLER) {
            p->sig_pending &= ~sig_bit(signo);
            continue;
        }
        if (a->handler == SIG_DFL_HANDLER) {
            int act = signal_default_action(signo);
            if (act == 1 || act == 4) {
                p->sig_pending &= ~sig_bit(signo);
                signal_terminate_process(p, cur, signo);
                return 0; /* unreachable */
            }
            p->sig_pending &= ~sig_bit(signo);
            apply_default_action(p, signo);
            if (p->stopped)
                continue;
            continue;
        }
        return 1; /* обработчик: цикл вернёт -EINTR, доставка - на выходе */
    }
}

/* --- sigframe --- */

#define REG_R8 0
#define REG_R9 1
#define REG_R10 2
#define REG_R11 3
#define REG_R12 4
#define REG_R13 5
#define REG_R14 6
#define REG_R15 7
#define REG_RDI 8
#define REG_RSI 9
#define REG_RBP 10
#define REG_RBX 11
#define REG_RDX 12
#define REG_RAX 13
#define REG_RCX 14
#define REG_RSP 15
#define REG_RIP 16
#define REG_EFL 17

#define SIGINFO_SIZE 128
#define UCONTEXT_SIZE 432
#define UC_MC_OFFS 40    /* uc_flags(8) + uc_link(8) + uc_stack(24) */
#define UC_SIGMASK_OFFS 296 /* 40 + sizeof(mcontext)=256 */
#define FRAME_OFF_UCONTEXT (8 + SIGINFO_SIZE)
#define FRAME_OFF_GREGS (FRAME_OFF_UCONTEXT + UC_MC_OFFS)
#define SIGFRAME_SIZE (FRAME_OFF_UCONTEXT + UCONTEXT_SIZE + 64)

struct sig_regs_snapshot {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, rflags;
};

/* Строит кадр на user-стеке при rsp_in; возвращает адрес кадра или 0.
   Заполняет greg-ы из snap. */
static uint64_t build_sigframe(struct process *p, thread_t *cur, int signo,
                               const struct sig_action *act,
                               const struct sig_regs_snapshot *snap)
{
    uint8_t frame[SIGFRAME_SIZE];
    uint64_t rsp = snap->rsp;
    uint64_t frame_addr;
    uint64_t *gregs;
    uint8_t *info;
    uint8_t *uc;
    memset(frame, 0, sizeof(frame));
    /* выбрать стек: обычный или altstack */
    if (p->altstack_size >= 2048 && !(p->altstack_flags & 1) &&
        (act->flags & SA_ONSTACK_L)) {
        rsp = p->altstack_sp + p->altstack_size;
    }
    frame_addr = (rsp - SIGFRAME_SIZE) & ~15ull;
    frame_addr += 8; /* ABI: на входе обработчика rsp % 16 == 8 */
    if (frame_addr + 8 > rsp)
        return 0;
    if (!process_translate(p, frame_addr) ||
        !process_translate(p, rsp - 8))
        return 0;
    /* [rsp] = restorer */
    *(uint64_t *)frame = act->restorer;
    /* siginfo */
    info = frame + 8;
    *(int32_t *)(info + 0) = signo;
    *(int32_t *)(info + 4) = 0; /* si_errno */
    *(int32_t *)(info + 8) = p->sigq[signo].code;
    if (p->sigq[signo].code >= 0) {
        *(uint64_t *)(info + 16) = p->sigq[signo].value; /* si_value */
    } else {
        *(uint32_t *)(info + 16) = p->sigq[signo].pid;
        *(uint32_t *)(info + 20) = p->sigq[signo].uid;
    }
    /* ucontext */
    uc = frame + FRAME_OFF_UCONTEXT;
    /* uc_stack: {sp, flags, size} */
    *(uint64_t *)(uc + 16) = p->altstack_sp;
    *(uint32_t *)(uc + 24) = p->altstack_size ? 0 : 2 /* SS_DISABLE */;
    *(uint64_t *)(uc + 32) = p->altstack_size;
    gregs = (uint64_t *)(frame + FRAME_OFF_GREGS);
    gregs[REG_R8] = snap->r8;
    gregs[REG_R9] = snap->r9;
    gregs[REG_R10] = snap->r10;
    gregs[REG_R11] = snap->r11;
    gregs[REG_R12] = snap->r12;
    gregs[REG_R13] = snap->r13;
    gregs[REG_R14] = snap->r14;
    gregs[REG_R15] = snap->r15;
    gregs[REG_RDI] = snap->rdi;
    gregs[REG_RSI] = snap->rsi;
    gregs[REG_RBP] = snap->rbp;
    gregs[REG_RBX] = snap->rbx;
    gregs[REG_RDX] = snap->rdx;
    gregs[REG_RAX] = snap->rax;
    gregs[REG_RCX] = snap->rcx;
    gregs[REG_RSP] = snap->rsp;
    gregs[REG_RIP] = snap->rip;
    gregs[REG_EFL] = snap->rflags;
    /* uc_sigmask: маска потока до доставки */
    *(uint64_t *)(uc + UC_SIGMASK_OFFS) = cur->sig_blocked;
    if (sys_copy_to_user(p, (void *)(uintptr_t)frame_addr, frame,
                         SIGFRAME_SIZE) != 0)
        return 0;
    return frame_addr;
}

static void apply_handler_mask(thread_t *cur, const struct sig_action *act,
                               int signo)
{
    cur->sig_blocked |= act->mask;
    if (!(act->flags & SA_NODEFER_L))
        cur->sig_blocked |= sig_bit(signo);
    cur->sig_blocked &= ~(sig_bit(9) | sig_bit(19));
}

/* Доставка на выходе из сисколла: переписывает syscall_regs. */
/* Сисколлы, перезапускаемые при SA_RESTART (как в Linux man 7 signal):
   read/write-семья и accept; poll/nanosleep/futex туда не входят. */
static bool sig_restartable_nr(uint64_t nr)
{
    switch (nr) {
    case 0:  /* read */
    case 1:  /* write */
    case 17: /* pread64 */
    case 18: /* pwrite64 */
    case 19: /* readv */
    case 20: /* writev */
    case 43: /* accept */
    case 44: /* sendto */
    case 45: /* recvfrom */
    case 46: /* sendmsg */
    case 47: /* recvmsg */
    case 288: /* accept4 */
    case 295: /* preadv */
    case 296: /* pwritev */
        return true;
    default:
        return false;
    }
}

void signal_deliver_syscall_exit(struct process *p, thread_t *cur,
                                 struct syscall_regs *regs, int64_t ret,
                                 uint64_t nr)
{
    struct sig_regs_snapshot snap;
    struct sig_action *act;
    uint64_t frame_addr;
    int signo;
    if (!p || !cur || !regs || p->exited)
        return;
    signo = sig_take_for_delivery(cur, false);
    if (signo <= 0)
        return;
    act = &p->sig_actions[signo];
    snap.r8 = regs->r8;
    snap.r9 = regs->r9;
    snap.r10 = regs->r10;
    snap.r11 = regs->r11;
    snap.r12 = regs->r12;
    snap.r13 = regs->r13;
    snap.r14 = regs->r14;
    snap.r15 = regs->r15;
    snap.rdi = regs->rdi;
    snap.rsi = regs->rsi;
    snap.rbp = regs->rbp;
    snap.rbx = regs->rbx;
    snap.rdx = regs->rdx;
    snap.rax = (uint64_t)ret;
    snap.rcx = regs->user_rip;
    snap.rsp = regs->user_rsp;
    snap.rip = regs->user_rip;
    snap.rflags = regs->r11 ? regs->r11 : 0x202;
    frame_addr = build_sigframe(p, cur, signo, act, &snap);
    if (!frame_addr) {
        /* Стек не вместил кадр - как SIGSEGV по умолчанию. */
        signal_terminate_process(p, cur, 11);
        return;
    }
    if (act->flags & SA_RESETHAND_L) {
        act->handler = SIG_DFL_HANDLER;
        act->flags = 0;
        act->restorer = 0;
        act->mask = 0;
    }
    apply_handler_mask(cur, act, signo);
    /* SA_RESTART: если сисколл вернул EINTR и обработчик это позволяет,
       rt_sigreturn перезапустит его (RIP на 2 байта назад, на syscall). */
    if (ret == -EINTR && act->handler != SIG_DFL_HANDLER &&
        act->handler != SIG_IGN_HANDLER && (act->flags & SA_RESTART_L) &&
        sig_restartable_nr(nr)) {
        cur->restart_pending = true;
        cur->restart_nr = nr;
    }
    regs->rdi = (uint64_t)signo;
    regs->rsi = frame_addr + 8;
    regs->rdx = frame_addr + FRAME_OFF_UCONTEXT;
    regs->rcx = act->handler;
    regs->user_rip = act->handler;
    regs->user_rsp = frame_addr;
}

/* Доставка по тику в прерванный user-контекст (frame — interrupt_frame). */
void signal_tick_hook(thread_t *cur, struct interrupt_frame *frame)
{
    struct process *p;
    struct sig_regs_snapshot snap;
    struct sig_action *act;
    uint64_t frame_addr;
    int signo;
    if (!cur)
        return;
    extra_timers_tick(cur);
    if (!frame || frame->cs != 0x1Bu)
        return;
    p = cur->process;
    if (!p || p->exited || p->stopped)
        return;
    if (cur->regs_dirty) {
        /* SETREGS/SINGLESTEP от трассировщика: применить снимок к user-frame.
           Порядок регистров syscall_regs и interrupt_frame совпадает. */
        uint64_t *dst = &frame->r15;
        memcpy(dst, cur->saved_regs, 15 * sizeof(uint64_t));
        frame->rsp = cur->saved_regs[15];
        frame->rip = cur->saved_regs[16];
        if (cur->saved_regs[4])
            frame->rflags = cur->saved_regs[4];
        cur->regs_dirty = false;
    }
    signo = sig_take_for_delivery(cur, true);
    if (signo <= 0)
        return;
    act = &p->sig_actions[signo];
    snap.r8 = frame->r8;
    snap.r9 = frame->r9;
    snap.r10 = frame->r10;
    snap.r11 = frame->r11;
    snap.r12 = frame->r12;
    snap.r13 = frame->r13;
    snap.r14 = frame->r14;
    snap.r15 = frame->r15;
    snap.rdi = frame->rdi;
    snap.rsi = frame->rsi;
    snap.rbp = frame->rbp;
    snap.rbx = frame->rbx;
    snap.rdx = frame->rdx;
    snap.rax = frame->rax;
    snap.rcx = frame->rcx;
    snap.rsp = frame->rsp;
    snap.rip = frame->rip;
    snap.rflags = frame->rflags;
    frame_addr = build_sigframe(p, cur, signo, act, &snap);
    if (!frame_addr) {
        mark_exited_by_signal(p, 11);
        sched_terminate_process_threads(p);
        cur->state = THREAD_STATE_DEAD;
        return;
    }
    if (act->flags & SA_RESETHAND_L) {
        act->handler = SIG_DFL_HANDLER;
        act->flags = 0;
        act->restorer = 0;
        act->mask = 0;
    }
    apply_handler_mask(cur, act, signo);
    frame->rdi = (uint64_t)signo;
    frame->rsi = frame_addr + 8;
    frame->rdx = frame_addr + FRAME_OFF_UCONTEXT;
    frame->rip = act->handler;
    frame->rsp = frame_addr;
}

/* --- сисколлы --- */

int64_t sys_rt_sigaction(struct process *p, uint64_t signum, uint64_t act_addr,
                         uint64_t oact_addr, uint64_t sigsetsize)
{
    uint8_t raw[32];
    uint8_t raw_old[32];
    struct sig_action *a;
    int signo = (int)signum;
    if (!p)
        return -EINVAL;
    if (sigsetsize != 8)
        return -EINVAL;
    if (signo < 1 || signo > 64)
        return -EINVAL;
    if (act_addr && (signo == 9 || signo == 19))
        return -EINVAL;
    a = &p->sig_actions[signo];
    memset(raw_old, 0, sizeof(raw_old));
    memcpy(raw_old + 0, &a->handler, 8);
    memcpy(raw_old + 8, &a->flags, 8);
    memcpy(raw_old + 16, &a->restorer, 8);
    memcpy(raw_old + 24, &a->mask, 8);
    if (oact_addr) {
        int r = sys_copy_to_user(p, (void *)(uintptr_t)oact_addr, raw_old, 32);
        if (r != 0)
            return r;
    }
    if (act_addr) {
        int r = sys_copy_from_user(p, raw, (const void *)(uintptr_t)act_addr, 32);
        if (r != 0)
            return r;
        memcpy(&a->handler, raw + 0, 8);
        memcpy(&a->flags, raw + 8, 8);
        memcpy(&a->restorer, raw + 16, 8);
        memcpy(&a->mask, raw + 24, 8);
        a->mask &= ~(sig_bit(9) | sig_bit(19));
    }
    return 0;
}

int64_t sys_rt_sigprocmask(struct process *p, thread_t *cur, uint64_t how,
                           uint64_t set_addr, uint64_t oset_addr,
                           uint64_t sigsetsize)
{
    uint64_t old_mask, new_mask;
    if (!cur)
        return -EINVAL;
    if (sigsetsize != 8)
        return -EINVAL;
    old_mask = cur->sig_blocked;
    if (oset_addr) {
        int r = sys_copy_to_user(p, (void *)(uintptr_t)oset_addr, &old_mask, 8);
        if (r != 0)
            return r;
    }
    if (!set_addr)
        return 0;
    if (sys_copy_from_user(p, &new_mask, (const void *)(uintptr_t)set_addr, 8) != 0)
        return -EFAULT;
    new_mask &= ~(sig_bit(9) | sig_bit(19));
    switch (how) {
    case SIG_BLOCK_L:
        cur->sig_blocked = old_mask | new_mask;
        break;
    case SIG_UNBLOCK_L:
        cur->sig_blocked = old_mask & ~new_mask;
        break;
    case SIG_SETMASK_L:
        cur->sig_blocked = new_mask;
        break;
    default:
        return -EINVAL;
    }
    (void)p;
    return 0;
}

int64_t sys_rt_sigpending(struct process *p, thread_t *cur, uint64_t set_addr,
                          uint64_t sigsetsize)
{
    uint64_t mask;
    if (!cur || !cur->process)
        return -EINVAL;
    if (sigsetsize != 8)
        return -EINVAL;
    /* POSIX: множество pending И заблокированных сигналов. */
    mask = cur->process->sig_pending & cur->sig_blocked;
    (void)p;
    return sys_copy_to_user(p, (void *)(uintptr_t)set_addr, &mask, 8);
}

int64_t sys_rt_sigsuspend(struct process *p, thread_t *cur, uint64_t mask_addr,
                          uint64_t sigsetsize)
{
    uint64_t new_mask, old_mask;
    if (!cur || !cur->process)
        return -EINVAL;
    if (sigsetsize != 8)
        return -EINVAL;
    if (sys_copy_from_user(p, &new_mask, (const void *)(uintptr_t)mask_addr, 8) != 0)
        return -EFAULT;
    new_mask &= ~(sig_bit(9) | sig_bit(19));
    old_mask = cur->sig_blocked;
    cur->sig_blocked = new_mask;
    for (;;) {
        if (signal_interruptible(cur)) {
            cur->sig_blocked = old_mask;
            return -EINTR;
        }
        sched_sleep_ms(10);
    }
}

static void fill_siginfo_user(struct process *p, int signo, uint8_t out[128])
{
    memset(out, 0, 128);
    *(int32_t *)(out + 0) = signo;
    *(int32_t *)(out + 8) = p->sigq[signo].code;
    if (p->sigq[signo].code >= 0)
        *(uint64_t *)(out + 16) = p->sigq[signo].value;
    else {
        *(uint32_t *)(out + 16) = p->sigq[signo].pid;
        *(uint32_t *)(out + 20) = p->sigq[signo].uid;
    }
}

int64_t sys_rt_sigtimedwait(struct process *p, thread_t *cur, uint64_t set_addr,
                            uint64_t info_addr, uint64_t timeout_addr,
                            uint64_t sigsetsize)
{
    uint64_t set = 0, dl = UINT64_MAX;
    (void)cur;
    if (!p)
        return -EINVAL;
    if (sigsetsize != 8)
        return -EINVAL;
    if (sys_copy_from_user(p, &set, (const void *)(uintptr_t)set_addr, 8) != 0)
        return -EFAULT;
    if (timeout_addr) {
        int64_t ts[2];
        if (sys_copy_from_user(p, ts, (const void *)(uintptr_t)timeout_addr, 16) != 0)
            return -EFAULT;
        if (ts[0] < 0)
            ts[0] = 0;
        dl = sched_get_time_ns() + (uint64_t)ts[0] * 1000000000ull +
             (uint64_t)ts[1];
    }
    for (;;) {
        uint64_t cand = pick_lowest(p->sig_pending & set);
        if (cand) {
            int signo = (int)cand;
            p->sig_pending &= ~sig_bit(signo);
            if (info_addr) {
                uint8_t info[128];
                fill_siginfo_user(p, signo, info);
                int r = sys_copy_to_user(p, (void *)(uintptr_t)info_addr, info, 128);
                if (r != 0)
                    return r;
            }
            return signo;
        }
        if (dl != UINT64_MAX && sched_get_time_ns() >= dl)
            return -EAGAIN;
        if (signal_interruptible(cur))
            return -EINTR;
        sched_sleep_ms(10);
    }
}

int64_t sys_rt_sigqueueinfo(struct process *p, uint64_t pid, uint64_t signo,
                            uint64_t info_addr)
{
    struct process *target;
    uint8_t info[128];
    int32_t code;
    uint64_t value = 0;
    (void)p;
    if (signo < 1 || signo > 64)
        return -EINVAL;
    target = process_by_pid(pid);
    if (!target)
        return -ESRCH;
    if (sys_copy_from_user(p, info, (const void *)(uintptr_t)info_addr, 128) != 0)
        return -EFAULT;
    code = *(int32_t *)(info + 8);
    if (code < 0)
        return -EINVAL;
    value = *(uint64_t *)(info + 16);
    signal_send_to_process(target, (int)signo, code, value,
                           p ? p->cred.euid : 0, p ? (uint32_t)p->pid : 0);
    return 0;
}

struct kill_all_ctx {
    struct process *self;
    uint64_t signo;
    int si_code;
    uint64_t si_value;
    uint32_t uid;
    uint32_t spid;
    uint64_t pgid;
    bool group_mode;
    bool any;
};

static void kill_all_cb(struct process *proc, void *vctx)
{
    struct kill_all_ctx *ctx = (struct kill_all_ctx *)vctx;
    if (!proc || proc->exited)
        return;
    if (ctx->group_mode) {
        if (proc->pgid != ctx->pgid)
            return;
        ctx->any = true;
        if (ctx->signo == 0)
            return;
        if (ctx->signo == 9 && proc != ctx->self) {
            proc->sig_pending |= sig_bit(9);
            mark_exited_by_signal(proc, 9);
            sched_terminate_process_threads(proc);
            return;
        }
        signal_send_to_process(proc, (int)ctx->signo, ctx->si_code,
                               ctx->si_value, ctx->uid, ctx->spid);
        return;
    }
    if (proc == ctx->self || proc->pid <= 1)
        return;
    if (ctx->signo != 0)
        signal_send_to_process(proc, (int)ctx->signo, ctx->si_code,
                               ctx->si_value, ctx->uid, ctx->spid);
}

int64_t sys_kill_pid(struct process *p, thread_t *cur, uint64_t pid,
                     uint64_t signo, int si_code, uint64_t si_value)
{
    uint32_t sender_uid = p ? p->cred.euid : 0;
    uint32_t sender_pid = p ? (uint32_t)p->pid : 0;
    struct process *target = NULL;
    if (signo > 64)
        return -EINVAL;
    if ((int64_t)pid > 0) {
        target = process_by_pid(pid);
    } else if ((int64_t)pid == 0 || (int64_t)pid < -1) {
        /* группа процессов: pid==0 - своя группа, pid<-1 - группа -pid */
        struct kill_all_ctx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.self = p;
        ctx.signo = signo;
        ctx.si_code = si_code;
        ctx.si_value = si_value;
        ctx.uid = sender_uid;
        ctx.spid = sender_pid;
        ctx.group_mode = true;
        ctx.pgid = (int64_t)pid == 0 ? (p ? p->pgid : 0)
                                     : (uint64_t)(-(int64_t)pid);
        process_list_foreach(kill_all_cb, &ctx);
        return ctx.any ? 0 : -ESRCH;
    } else if ((int64_t)pid == -1) {
        /* Всем процессам, кроме инициатора и init-контекста pid 0/1. */
        struct kill_all_ctx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.self = p;
        ctx.signo = signo;
        ctx.si_code = si_code;
        ctx.si_value = si_value;
        ctx.uid = sender_uid;
        ctx.spid = sender_pid;
        process_list_foreach(kill_all_cb, &ctx);
        return 0;
    }
    if (!target)
        return -ESRCH;
    if (target->exited)
        return -ESRCH;
    if (signo == 0)
        return 0;
    /* SIGKILL чужому процессу применяем сразу, своему - через pending
       (доставка на выходе из этого же сисколла/по тику). */
    if (signo == 9 && target != p) {
        target->sig_pending |= sig_bit(9);
        mark_exited_by_signal(target, 9);
        sched_terminate_process_threads(target);
        return 0;
    }
    signal_send_to_process(target, (int)signo, si_code, si_value, sender_uid,
                           sender_pid);
    (void)cur;
    return 0;
}

struct pgid_exists_ctx {
    uint64_t pgid;
    uint64_t sid;
    bool found;
};

static void pgid_exists_cb(struct process *proc, void *vctx)
{
    struct pgid_exists_ctx *ctx = (struct pgid_exists_ctx *)vctx;
    if (proc && !proc->exited && proc->pgid == ctx->pgid &&
        proc->sid == ctx->sid)
        ctx->found = true;
}

int64_t sys_getpgid(struct process *p, uint64_t pid)
{
    struct process *t;
    if (!p)
        return -EINVAL;
    if (pid == 0)
        return (int64_t)p->pgid;
    t = process_by_pid(pid);
    if (!t || t->exited)
        return -ESRCH;
    return (int64_t)t->pgid;
}

int64_t sys_getpgrp(struct process *p)
{
    return p ? (int64_t)p->pgid : -EINVAL;
}

int64_t sys_getsid(struct process *p, uint64_t pid)
{
    struct process *t;
    if (!p)
        return -EINVAL;
    if (pid == 0)
        return (int64_t)p->sid;
    t = process_by_pid(pid);
    if (!t || t->exited)
        return -ESRCH;
    return (int64_t)t->sid;
}

int64_t sys_setsid(struct process *p)
{
    if (!p)
        return -EINVAL;
    if (p->pid == p->pgid)
        return -EPERM; /* уже лидер группы процессов */
    p->sid = p->pid;
    p->pgid = p->pid;
    return (int64_t)p->pid;
}

int64_t sys_setpgid(struct process *p, uint64_t pid, uint64_t pgid)
{
    struct process *t;
    uint64_t newpgid;
    if (!p)
        return -EINVAL;
    t = pid == 0 ? p : process_by_pid(pid);
    if (!t || t->exited)
        return -ESRCH;
    if (t != p && t->ppid != p->pid)
        return -EPERM;
    if (t->pid == t->sid)
        return -EPERM; /* лидер сессии */
    newpgid = pgid == 0 ? t->pid : pgid;
    if (newpgid != t->pid) {
        struct pgid_exists_ctx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.pgid = newpgid;
        ctx.sid = t->sid;
        process_list_foreach(pgid_exists_cb, &ctx);
        if (!ctx.found)
            return -EPERM;
    }
    t->pgid = newpgid;
    return 0;
}

int64_t sys_sigaltstack(struct process *p, uint64_t ss_addr, uint64_t oss_addr)
{
    uint8_t out[24];
    uint8_t in[24];
    if (!p)
        return -EINVAL;
    memset(out, 0, sizeof(out));
    *(uint64_t *)(out + 0) = p->altstack_sp;
    *(uint32_t *)(out + 8) = p->altstack_size ? (uint32_t)p->altstack_flags : 2;
    *(uint64_t *)(out + 16) = p->altstack_size;
    if (oss_addr) {
        int r = sys_copy_to_user(p, (void *)(uintptr_t)oss_addr, out, 24);
        if (r != 0)
            return r;
    }
    if (!ss_addr)
        return 0;
    if (sys_copy_from_user(p, in, (const void *)(uintptr_t)ss_addr, 24) != 0)
        return -EFAULT;
    {
        uint64_t sp = *(uint64_t *)(in + 0);
        uint32_t flags = *(uint32_t *)(in + 8);
        uint64_t size = *(uint64_t *)(in + 16);
        if (flags & 2 /* SS_DISABLE */) {
            p->altstack_sp = 0;
            p->altstack_size = 0;
            p->altstack_flags = 0;
            return 0;
        }
        if (size < 2048)
            return -ENOMEM;
        p->altstack_sp = sp;
        p->altstack_size = (uint32_t)size;
        p->altstack_flags = 0;
    }
    return 0;
}

int64_t sys_rt_sigreturn(struct process *p, thread_t *cur,
                         struct syscall_regs *regs)
{
    uint8_t frame[SIGFRAME_SIZE];
    uint64_t *gregs;
    uint8_t *uc;
    uint64_t rsp;
    if (!p || !cur || !regs)
        return -EFAULT;
    rsp = regs->user_rsp;
    if (sys_copy_from_user(p, frame, (const void *)(uintptr_t)rsp,
                           SIGFRAME_SIZE) != 0)
        return -EFAULT;
    uc = frame + FRAME_OFF_UCONTEXT;
    gregs = (uint64_t *)(frame + FRAME_OFF_GREGS);
    if (gregs[REG_RSP] == 0 || gregs[REG_RIP] == 0)
        return -EFAULT;
    regs->r8 = gregs[REG_R8];
    regs->r9 = gregs[REG_R9];
    regs->r10 = gregs[REG_R10];
    regs->r11 = gregs[REG_R11];
    regs->r12 = gregs[REG_R12];
    regs->r13 = gregs[REG_R13];
    regs->r14 = gregs[REG_R14];
    regs->r15 = gregs[REG_R15];
    regs->rdi = gregs[REG_RDI];
    regs->rsi = gregs[REG_RSI];
    regs->rbp = gregs[REG_RBP];
    regs->rbx = gregs[REG_RBX];
    regs->rdx = gregs[REG_RDX];
    regs->rcx = gregs[REG_RCX];
    regs->user_rsp = gregs[REG_RSP];
    regs->user_rip = gregs[REG_RIP];
    regs->r11 = gregs[REG_EFL] ? gregs[REG_EFL] : regs->r11;
    regs->rbx = gregs[REG_RBX];
    cur->sig_blocked = *(uint64_t *)(uc + UC_SIGMASK_OFFS) &
                       ~(sig_bit(9) | sig_bit(19));
    if (cur->restart_pending) {
        /* SA_RESTART: перемотать на инструкцию syscall (0F 05, 2 байта),
           rax = номер прерванного сисколла; аргументы уже восстановлены. */
        cur->restart_pending = false;
        regs->rax = cur->restart_nr;
        regs->user_rip -= 2;
        return (int64_t)cur->restart_nr;
    }
    /* rax пользователю -(saved) - вернётся как результат сисколла. */
    return (int64_t)gregs[REG_RAX];
}

void signal_reset_on_exec(struct process *p)
{
    if (!p)
        return;
    for (int s = 1; s <= 64; s++) {
        if (p->sig_actions[s].handler != SIG_IGN_HANDLER) {
            p->sig_actions[s].handler = 0;
            p->sig_actions[s].flags = 0;
            p->sig_actions[s].restorer = 0;
            p->sig_actions[s].mask = 0;
        }
    }
    p->sig_pending = 0;
    p->stopped = false;
    p->altstack_sp = 0;
    p->altstack_size = 0;
    p->altstack_flags = 0;
}
