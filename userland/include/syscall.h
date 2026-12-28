#pragma once

#include <stdint.h>
#include <stddef.h>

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

static inline long __syscall6(long nr, long a1, long a2, long a3, long a4,
                              long a5, long a6)
{
    long ret;
    register long r10 asm("r10") = a4;
    register long r8 asm("r8") = a5;
    register long r9 asm("r9") = a6;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8),
                   "r"(r9)
                 : "rcx", "r11", "memory");
    return ret;
}

static inline long __syscall0(long nr)
{
    return __syscall6(nr, 0, 0, 0, 0, 0, 0);
}

static inline long __syscall1(long nr, long a1)
{
    return __syscall6(nr, a1, 0, 0, 0, 0, 0);
}

static inline long __syscall2(long nr, long a1, long a2)
{
    return __syscall6(nr, a1, a2, 0, 0, 0, 0);
}

static inline long __syscall3(long nr, long a1, long a2, long a3)
{
    return __syscall6(nr, a1, a2, a3, 0, 0, 0);
}

static inline long __syscall4(long nr, long a1, long a2, long a3, long a4)
{
    return __syscall6(nr, a1, a2, a3, a4, 0, 0);
}

static inline long __syscall5(long nr, long a1, long a2, long a3, long a4,
                              long a5)
{
    return __syscall6(nr, a1, a2, a3, a4, a5, 0);
}
