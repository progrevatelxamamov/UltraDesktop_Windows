bits 64

extern syscall_dispatch
extern g_syscall_rsp_current

global syscall_entry_asm

section .text

syscall_entry_asm:
    swapgs
    mov [rel sc_user_rsp], rsp
    mov rsp, [rel g_syscall_rsp_current]
    push rcx
    push qword [rel sc_user_rsp]
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov r9, [rsp + 56]
    mov r8, [rsp + 40]
    mov rcx, [rsp + 88]
    mov rdx, [rsp + 80]
    mov rsi, [rsp + 72]
    mov rdi, [rsp + 112]
    mov r10, [rsp + 48]
    lea r11, [rsp]
    push r11
    push r10
    sub rsp, 8
    call syscall_dispatch
    add rsp, 8
    pop r10
    pop r10
    mov [rsp + 112], rax
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    mov rsp, [rsp]
    swapgs
    sysretq

section .data

sc_user_rsp: dq 0
