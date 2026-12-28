#ifndef SYSCALL_H
#define SYSCALL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <process/process.h>
#include <fs/vfs.h>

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

/* Номера - Linux x86-64 ABI: glibc и стандартные программы ходят сюда. */
#define SYS_read            0
#define SYS_write           1
#define SYS_open            2
#define SYS_close           3
#define SYS_stat            4
#define SYS_fstat           5
#define SYS_lstat           6
#define SYS_poll            7
#define SYS_lseek           8
#define SYS_mmap            9
#define SYS_mprotect        10
#define SYS_munmap          11
#define SYS_brk             12
#define SYS_ioctl           16
#define SYS_pread64         17
#define SYS_pwrite64        18
#define SYS_readv           19
#define SYS_writev          20
#define SYS_access          21
#define SYS_pipe            22
#define SYS_dup             32
#define SYS_dup2            33
#define SYS_select          23
#define SYS_sched_yield     24
#define SYS_nanosleep       35
#define SYS_getpid          39
#define SYS_socket          41
#define SYS_connect         42
#define SYS_accept          43
#define SYS_sendto          44
#define SYS_recvfrom        45
#define SYS_sendmsg         46
#define SYS_recvmsg         47
#define SYS_shutdown        48
#define SYS_bind            49
#define SYS_listen          50
#define SYS_getsockname     51
#define SYS_getpeername     52
#define SYS_socketpair      53
#define SYS_setsockopt      54
#define SYS_getsockopt      55
#define SYS_clone           56
#define SYS_fork            57
#define SYS_vfork           58
#define SYS_execve          59
#define SYS_exit            60
#define SYS_wait4           61
#define SYS_kill            62
#define SYS_uname           63
#define SYS_fcntl           72
#define SYS_ftruncate       77
#define SYS_getcwd          79
#define SYS_chdir           80
#define SYS_rename          82
#define SYS_mkdir           83
#define SYS_rmdir           84
#define SYS_link            86
#define SYS_unlink          87
#define SYS_symlink         88
#define SYS_readlink        89
#define SYS_chmod           90
#define SYS_chown           92
#define SYS_gettimeofday    96
#define SYS_getuid          102
#define SYS_getgid          104
#define SYS_setuid          105
#define SYS_setgid          106
#define SYS_geteuid         107
#define SYS_getegid         108
#define SYS_sync            162
#define SYS_arch_prctl      158
#define SYS_gettid          186
#define SYS_futex           202
#define SYS_epoll_create    213
#define SYS_epoll_wait      232
#define SYS_epoll_ctl       233
#define SYS_clock_gettime   228
#define SYS_exit_group      231
#define SYS_pselect6        270
#define SYS_ppoll           271
#define SYS_epoll_pwait     281
#define SYS_accept4         288
#define SYS_epoll_create1   291
#define SYS_pipe2           293
#define SYS_prlimit64       302
#define SYS_getrandom       318
#define SYS_memfd_create    319
#define SYS_clone3          435
#define SYS_openat          257
#define SYS_newfstatat      262
#define SYS_getdents64      217
#define SYS_set_tid_address 218
#define SYS_set_robust_list 273

#define O_CLOEXEC           02000000
#define O_ACCMODE           03
#define SOCK_NONBLOCK_FLAG  04000
#define SOCK_CLOEXEC_FLAG   02000000

#define ARCH_SET_GS         0x1001
#define ARCH_SET_FS         0x1002
#define ARCH_GET_FS         0x1003
#define ARCH_GET_GS         0x1004

void syscall_init(void);
int64_t syscall_dispatch(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5, uint64_t a6,
                         struct syscall_regs *regs);

/* Общие помощники пользователям (реализованы в syscall.c). */
bool sys_user_range_ok(struct process *p, uint64_t addr, uint64_t size);
int sys_copy_from_user(struct process *p, void *dst, const void *src,
                       size_t n);
int sys_copy_to_user(struct process *p, void *dst, const void *src, size_t n);
int sys_strncpy_from_user(struct process *p, char *dst, const char *src,
                          size_t max);
int sys_make_absolute(struct process *p, const char *path, char *out,
                      size_t cap);
/* Linux struct stat (144 байта) из нашего vfs_stat. */
int linux_copy_stat(struct process *p, uint64_t buf_addr,
                    const struct vfs_stat *st);

/* mmap бэкендов (sys_linux.c), вызывается из sys_mmap в syscall.c. */
int64_t sys_mmap_memfd(struct process *p, struct open_file_desc *ofd,
                       uint64_t addr, uint64_t len, uint64_t prot,
                       uint64_t flags, uint64_t offset);
int64_t sys_mmap_file(struct process *p, struct open_file_desc *ofd,
                      uint64_t addr, uint64_t len, uint64_t prot,
                      uint64_t flags, uint64_t offset);
/* Перехваты /dev/shm и /proc/self/fd в sys_open. */
int shm_sys_open(struct process *p, const char *name, uint64_t flags,
                 uint64_t mode);
int procfd_sys_open(struct process *p, int fd);

/* Обработчики новых сисколлов (sys_linux.c). */
int64_t sys_socket(struct process *p, uint64_t domain, uint64_t type,
                   uint64_t protocol);
int64_t sys_bind(struct process *p, uint64_t fd, uint64_t addr, uint64_t len);
int64_t sys_listen_sock(struct process *p, uint64_t fd, uint64_t backlog);
int64_t sys_accept_sock(struct process *p, uint64_t fd, uint64_t addr,
                        uint64_t len_addr, uint64_t flags);
int64_t sys_connect(struct process *p, uint64_t fd, uint64_t addr,
                    uint64_t len);
int64_t sys_getsockname(struct process *p, uint64_t fd, uint64_t addr,
                        uint64_t len_addr, bool peer);
int64_t sys_setsockopt(struct process *p, uint64_t fd, uint64_t level,
                       uint64_t optname, uint64_t optval, uint64_t optlen);
int64_t sys_getsockopt(struct process *p, uint64_t fd, uint64_t level,
                       uint64_t optname, uint64_t optval, uint64_t optlen_addr);
int64_t sys_shutdown_sock(struct process *p, uint64_t fd, uint64_t how);
int64_t sys_sendto(struct process *p, uint64_t fd, uint64_t buf, uint64_t len,
                   uint64_t flags, uint64_t addr, uint64_t addrlen);
int64_t sys_recvfrom(struct process *p, uint64_t fd, uint64_t buf,
                     uint64_t len, uint64_t flags, uint64_t addr,
                     uint64_t addrlen_addr);
int64_t sys_sendmsg(struct process *p, uint64_t fd, uint64_t msg, uint64_t flags);
int64_t sys_recvmsg(struct process *p, uint64_t fd, uint64_t msg, uint64_t flags);
int64_t sys_socketpair(struct process *p, uint64_t domain, uint64_t type,
                       uint64_t protocol, uint64_t sv);
int64_t sys_poll(struct process *p, uint64_t fds, uint64_t nfds,
                 uint64_t timeout_ms);
int64_t sys_ppoll(struct process *p, uint64_t fds, uint64_t nfds,
                  uint64_t ts_addr, uint64_t sigmask, uint64_t sigsetsize);
int64_t sys_select(struct process *p, uint64_t nfds, uint64_t readfds,
                   uint64_t writefds, uint64_t exceptfds, uint64_t tv_addr);
int64_t sys_epoll_create(struct process *p, uint64_t flags);
int64_t sys_epoll_ctl(struct process *p, uint64_t epfd, uint64_t op,
                      uint64_t fd, uint64_t ev_addr);
int64_t sys_epoll_wait(struct process *p, uint64_t epfd, uint64_t events,
                       uint64_t maxevents, uint64_t timeout_ms,
                       uint64_t sigmask);
int64_t sys_futex(struct process *p, thread_t *cur, uint64_t uaddr,
                  uint64_t op, uint64_t val, uint64_t val2, uint64_t val3,
                  uint64_t val4);
int sys_open_abs(struct process *p, const char *apath, uint64_t flags,
                 uint64_t mode);
int64_t sys_clone(struct process *p, thread_t *cur,
                  struct syscall_regs *regs, uint64_t flags, uint64_t stack,
                  uint64_t ptid, uint64_t tls, uint64_t ctid);
int64_t sys_clone3(struct process *p, thread_t *cur,
                   struct syscall_regs *regs, uint64_t args_addr,
                   uint64_t size);
int64_t sys_memfd_create(struct process *p, uint64_t name_addr,
                         uint64_t flags);
int64_t sys_pipe2(struct process *p, uint64_t pipefd_addr, uint64_t flags);
int64_t sys_getrandom(struct process *p, uint64_t buf, uint64_t len,
                      uint64_t flags);
int64_t sys_readv(struct process *p, uint64_t fd, uint64_t iov, uint64_t cnt,
                  uint64_t is_write, int64_t pos);
int64_t sys_openat(struct process *p, uint64_t dirfd, uint64_t path_addr,
                   uint64_t flags, uint64_t mode);
int64_t sock_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count);
int64_t sock_write_ofd(struct open_file_desc *ofd, const void *buf,
                       uint64_t count);
int64_t pipe_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count,
                      bool nonblock);
int64_t pipe_write_ofd(struct open_file_desc *ofd, const void *buf,
                       uint64_t count, bool nonblock);
void sock_set_nonblock(struct open_file_desc *ofd, bool on);

#endif
