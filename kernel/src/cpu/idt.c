#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <klog.h>
#include <kpcontrol.h>
#include <cpu/idt.h>
#include <uacpi/kernel_api.h>
#include <uacpi/types.h>
#include <uacpi/platform/arch_helpers.h>
#include <scheduler/scheduler.h>
#include <process/process.h>
#include <services/bsod.h>
#include <services/hal_apic.h>
#include <services/irqservice.h>
#include <syscall/syscall.h>

static const char *exception_names[32] = {
    [0]  = "Divide Error",
    [1]  = "Debug",
    [2]  = "NMI",
    [3]  = "Breakpoint",
    [4]  = "Overflow",
    [5]  = "Bound Range Exceeded",
    [6]  = "Invalid Opcode",
    [7]  = "Device Not Available",
    [8]  = "Double Fault",
    [9]  = "Coprocessor Segment Overrun",
    [10] = "Invalid TSS",
    [11] = "Segment Not Present",
    [12] = "Stack-Segment Fault",
    [13] = "General Protection Fault",
    [14] = "Page Fault",
    [15] = "Reserved",
    [16] = "x87 FP Exception",
    [17] = "Alignment Check",
    [18] = "Machine Check",
    [19] = "SIMD FP Exception",
    [20] = "Virtualization Exception",
    [21] = "Control Protection",
    [29] = "This not error, this scheduler call",
    [30] = "Security Exception",
};

void control_handler(struct interrupt_frame *f) {
    irqservice_dispatch(f);
}

void exception_handler(struct interrupt_frame *f) {
    if (!(f->vector < 32)) {
        control_handler(f);
        return;
    }

    if (f->vector == 29) return;

    /* #DB (1) и #BP (3) в user-пространстве: трассировка/обычный SIGTRAP,
       вместо общего panic-halt ниже. */
    if ((f->vector == 1 || f->vector == 3) && (f->cs & 3) == 3) {
        thread_t *cur = sched_get_current();
        if (cur && cur->process && !cur->process->exited) {
            struct process *pr = cur->process;
            f->rflags &= ~0x100ull; /* снять TF, иначе немедленный #DB снова */
            if (f->vector == 1 && cur->ptrace_singlestep) {
                cur->ptrace_singlestep = false;
                if (pr->ptrace_tracer) {
                    pr->stopped = true;
                    pr->ptrace_stopped = true;
                    pr->stop_signal = 5; /* SIGTRAP */
                    pr->stop_reported = false;
                    struct process *tr = process_by_pid(pr->ptrace_tracer);
                    if (tr)
                        sched_wake_process_threads(tr);
                }
                return;
            }
            signal_send_to_process(pr, 5, -128 /* SI_KERNEL */, 0, 0, 0);
            return;
        }
    }

    if ((f->vector == 14 || f->vector == 13) && (f->cs & 3) == 3) {
        thread_t *cur = sched_get_current();
        if (cur && cur->process) {
            uint64_t cr2 = 0;
            if (f->vector == 14)
                __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
            klog_loginfo("[fault] user thread tid=%llu pid=%llu vector=%llu rip=0x%llx cr2=0x%llx err=0x%llx\n\r",
                         (unsigned long long)cur->tid,
                         (unsigned long long)cur->process->pid,
                         (unsigned long long)f->vector,
                         (unsigned long long)f->rip,
                         (unsigned long long)cr2,
                         (unsigned long long)f->error_code);
            /* ВРЕМЕННАЯ диагностика: байты по rip как видит CPU и как видит
             * программный обход таблиц процесса. */
            {
                uint64_t cpu_b = 0, sw_b = 0;
                uint64_t cr3_now = 0;
                __asm__ volatile("mov %%cr3, %0" : "=r"(cr3_now));
                memcpy(&cpu_b, (const void *)(uintptr_t)f->rip, 8);
                void *k = process_kva(cur->process, f->rip);
                if (k)
                    memcpy(&sw_b, k, 8);
                klog_loginfo("[fault-diag] rip=0x%llx cpu=0x%llx sw=0x%llx cr3=0x%llx pml4_phys=0x%llx\n\r",
                             (unsigned long long)f->rip,
                             (unsigned long long)cpu_b,
                             (unsigned long long)sw_b,
                             (unsigned long long)cr3_now,
                             (unsigned long long)cur->process->pml4_phys);
            }
            process_exit(cur->process, 139);
            /* Не возвращаемся в разбор исключения: поток мёртв, переключение
               сделает заглушка прерывания по g_switch_rsp. */
            sched_terminate_from_irq();
            return;
        }
    }

    const char *name = (f->vector < 32 && exception_names[f->vector])
                       ? exception_names[f->vector]
                       : "Unknown";

    klog_loginfo("=== EXCEPTION %llu: %s ===\n\r",
                 (unsigned long long)f->vector, name);

    klog_loginfo("  error_code=0x%016llx  rip=0x%016llx\n\r",
                 (unsigned long long)f->error_code,
                 (unsigned long long)f->rip);
    klog_loginfo("  cs=0x%04llx  rflags=0x%016llx  rsp=0x%016llx  ss=0x%04llx\n\r",
                 (unsigned long long)f->cs,
                 (unsigned long long)f->rflags,
                 (unsigned long long)f->rsp,
                 (unsigned long long)f->ss);

    klog_loginfo("  rax=0x%016llx rbx=0x%016llx rcx=0x%016llx rdx=0x%016llx\n\r",
                 (unsigned long long)f->rax, (unsigned long long)f->rbx,
                 (unsigned long long)f->rcx, (unsigned long long)f->rdx);
    klog_loginfo("  rsi=0x%016llx rdi=0x%016llx rbp=0x%016llx\n\r",
                 (unsigned long long)f->rsi, (unsigned long long)f->rdi,
                 (unsigned long long)f->rbp);
    
    uint16_t ds, es, fs, gs;
    __asm__ volatile("mov %%ds, %0" : "=r"(ds));
    __asm__ volatile("mov %%es, %0" : "=r"(es));
    __asm__ volatile("mov %%fs, %0" : "=r"(fs));
    __asm__ volatile("mov %%gs, %0" : "=r"(gs));
    klog_loginfo("  ds=0x%04x es=0x%04x fs=0x%04x gs=0x%04x\n\r",
                ds, es, fs, gs);

    if (f->vector == 14) {
        uint64_t cr2;
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
        klog_loginfo("  cr2=0x%016llx\n", (unsigned long long)cr2);
    }

    /* Критическая ошибка ядра: синий экран смерти (никогда не возвращается). */
    bsod_panic_frame(f, name);

    __asm__ volatile("cli");
    for (;;) __asm__ volatile("hlt");
}

typedef struct {
	uint16_t    isr_low;      // The lower 16 bits of the ISR's address
	uint16_t    kernel_cs;    // The GDT segment selector that the CPU will load into CS before calling the ISR
	uint8_t	    ist;          // The IST in the TSS that the CPU will load into RSP; set to zero for now
	uint8_t     attributes;   // Type and attributes; see the IDT page
	uint16_t    isr_mid;      // The higher 16 bits of the lower 32 bits of the ISR's address
	uint32_t    isr_high;     // The higher 32 bits of the ISR's address
	uint32_t    reserved;     // Set to zero
} __attribute__((packed)) idt_entry_t;

__attribute__((aligned(0x10))) 
static idt_entry_t idt[256]; // Create an array of IDT entries; aligned for performance

typedef struct {
	uint16_t	limit;
	uint64_t	base;
} __attribute__((packed)) idtr_t;

static idtr_t idtr;

void idt_set_descriptor(uint8_t vector, void *isr, uint8_t flags) {
    idt_entry_t *d = &idt[vector];
    uint64_t addr = (uint64_t)(uintptr_t)isr;

    d->isr_low    = (uint16_t)(addr & 0xFFFF);
    d->isr_mid    = (uint16_t)((addr >> 16) & 0xFFFF);
    d->isr_high   = (uint32_t)(addr >> 32);

    d->kernel_cs  = 0x08;
    d->ist        = 0;
    d->attributes = flags;
    d->reserved   = 0;
}

static bool vectors[256];

extern void* isr_stub_table[];

void idt_init(void) {
    idtr.base = (uintptr_t)&idt[0];
    idtr.limit = (uint16_t)sizeof(idt_entry_t) * 256 - 1;

    for (uint16_t vector = 0; vector < 256; vector++) {
        idt_set_descriptor((uint8_t)vector, isr_stub_table[vector], 0x8E);
        vectors[vector] = true;
    }

    __asm__ volatile ("lidt %0" : : "m"(idtr));
}