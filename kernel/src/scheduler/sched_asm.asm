bits 64

extern sched_thread_exit

global kernel_thread_entry_trampoline

kernel_thread_entry_trampoline:
    mov rdi, r13
    call r12
    call sched_thread_exit
    ud2