#ifndef SYSCALL_H
#define SYSCALL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <process/process.h>

struct syscall_regs {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rbp;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;
    uint64_t user_rsp;
    uint64_t user_rip;
};

#define SYS_read            0
#define SYS_write           1
#define SYS_open            2
#define SYS_close           3
#define SYS_fstat           4
#define SYS_lseek           5
#define SYS_mmap            6
#define SYS_mprotect        7
#define SYS_munmap          8
#define SYS_brk             9
#define SYS_ioctl           10
#define SYS_execve          11
#define SYS_fork            12
#define SYS_exit            13
#define SYS_wait4           14
#define SYS_getpid          15
#define SYS_gettid          16
#define SYS_getuid          17
#define SYS_geteuid         18
#define SYS_getgid          19
#define SYS_getegid         20
#define SYS_setuid          21
#define SYS_setgid          22
#define SYS_sched_yield     23
#define SYS_clock_gettime   24
#define SYS_nanosleep       25
#define SYS_dup             26
#define SYS_dup2            27
#define SYS_fcntl           28
#define SYS_access          29
#define SYS_mkdir           30
#define SYS_rmdir           31
#define SYS_unlink          32
#define SYS_rename          33
#define SYS_link            34
#define SYS_symlink         35
#define SYS_readlink        36
#define SYS_chdir           37
#define SYS_getcwd          38
#define SYS_chmod           39
#define SYS_chown           40
#define SYS_stat            41
#define SYS_lstat           42
#define SYS_ftruncate       43
#define SYS_sync            44
#define SYS_kill            45
#define SYS_arch_prctl      46
#define SYS_getdents64      47
#define SYS_pipe            48
#define SYS_uname           49
#define SYS_gettimeofday    50
#define SYS_exit_group      51

#define ARCH_SET_GS         0x1001
#define ARCH_SET_FS         0x1002
#define ARCH_GET_FS         0x1003
#define ARCH_GET_GS         0x1004

void syscall_init(void);
int64_t syscall_dispatch(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5, uint64_t a6,
                         struct syscall_regs *regs);

#endif
