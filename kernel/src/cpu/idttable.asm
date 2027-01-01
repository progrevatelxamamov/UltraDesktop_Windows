bits 64

extern exception_handler
extern g_switch_rsp

%macro isr_err_stub 1
isr_stub_%+%1:
    push qword %1
    jmp  isr_common_stub
%endmacro

%macro isr_no_err_stub 1
isr_stub_%+%1:
    push qword 0
    push qword %1
    jmp  isr_common_stub
%endmacro

isr_common_stub:
    ; Прерывание из пользовательского режима (CS в кадре, RPL=3): включить GS ядра.
    ; В кадре: [rsp]=вектор, [rsp+8]=код ошибки, [rsp+16]=RIP, [rsp+24]=CS.
    test byte [rsp + 24], 3
    jz  .entry_noswap
    swapgs
.entry_noswap:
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

    mov rdi, rsp
    call exception_handler

    ; ---- context switch hook ----
    mov rax, [rel g_switch_rsp]
    test rax, rax
    jz  .no_switch
    mov rsp, rax
    mov qword [rel g_switch_rsp], 0
.no_switch:
    ; -----------------------------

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

    ; Возврат в пользовательский режим: вернуть пользовательский GS.
    ; Проверяем CS уже того кадра, в который возвращаемся (после mov rsp, rax).
    test byte [rsp + 24], 3
    jz  .exit_noswap
    swapgs
.exit_noswap:
    add rsp, 16
    iretq

isr_err_stub 8
isr_err_stub 10
isr_err_stub 11
isr_err_stub 12
isr_err_stub 13
isr_err_stub 14
isr_err_stub 17
isr_err_stub 21
isr_err_stub 29
isr_err_stub 30

isr_no_err_stub 0
isr_no_err_stub 1
isr_no_err_stub 2
isr_no_err_stub 3
isr_no_err_stub 4
isr_no_err_stub 5
isr_no_err_stub 6
isr_no_err_stub 7
isr_no_err_stub 9
isr_no_err_stub 15
isr_no_err_stub 16
isr_no_err_stub 18
isr_no_err_stub 19
isr_no_err_stub 20
isr_no_err_stub 22
isr_no_err_stub 23
isr_no_err_stub 24
isr_no_err_stub 25
isr_no_err_stub 26
isr_no_err_stub 27
isr_no_err_stub 28
isr_no_err_stub 31

%assign i 32
%rep 224
    isr_no_err_stub i
%assign i i+1
%endrep

global isr_stub_table
isr_stub_table:
%assign i 0
%rep 256
    dq isr_stub_%+i
%assign i i+1
%endrep