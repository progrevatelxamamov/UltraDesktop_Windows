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


/* --- уровень lx: сигналы, таймеры, *at, io_uring, разное --- */
#define SYS_rt_sigaction    13
#define SYS_rt_sigprocmask  14
#define SYS_rt_sigreturn    15
#define SYS_mremap          25
#define SYS_mincore         27
#define SYS_madvise         28
#define SYS_shmget          29
#define SYS_shmat           30
#define SYS_shmctl          31
#define SYS_getitimer       36
#define SYS_alarm           37
#define SYS_setitimer       38
#define SYS_sendfile        40
#define SYS_shmdt           67
#define SYS_flock           73
#define SYS_fsync           74
#define SYS_fdatasync       75
#define SYS_ptrace          101
#define SYS_rt_sigpending   127
#define SYS_rt_sigtimedwait 128
#define SYS_rt_sigqueueinfo 129
#define SYS_rt_sigsuspend   130
#define SYS_sigaltstack     131
#define SYS_personality     135
#define SYS_statfs          137
#define SYS_fstatfs         138
#define SYS_mlock           149
#define SYS_munlock         150
#define SYS_mlockall        151
#define SYS_munlockall      152
#define SYS_pivot_root      155
#define SYS_prctl           157
#define SYS_chroot          161
#define SYS_mount           165
#define SYS_umount2         166
#define SYS_tkill           200
#define SYS_sched_setaffinity 203
#define SYS_sched_getaffinity 204
#define SYS_io_setup        206
#define SYS_io_destroy      207
#define SYS_io_getevents    208
#define SYS_io_submit       209
#define SYS_io_cancel       210
#define SYS_timer_create    222
#define SYS_timer_gettime   224
#define SYS_timer_getoverrun 225
#define SYS_timer_settime   223
#define SYS_timer_delete    226
#define SYS_clock_nanosleep 230
#define SYS_tgkill          234
#define SYS_waitid          247
#define SYS_inotify_add_watch 254
#define SYS_inotify_rm_watch  255
#define SYS_mkdirat         258
#define SYS_mknodat         259
#define SYS_fchownat        260
#define SYS_futimesat       261
#define SYS_unlinkat        263
#define SYS_renameat        264
#define SYS_linkat          265
#define SYS_symlinkat       266
#define SYS_readlinkat      267
#define SYS_fchmodat        268
#define SYS_faccessat       269
#define SYS_unshare         272
#define SYS_get_robust_list 274
#define SYS_splice          275
#define SYS_tee             276
#define SYS_vmsplice        278
#define SYS_utimensat       280
#define SYS_signalfd        282
#define SYS_timerfd_create  283
#define SYS_eventfd         284
#define SYS_fallocate       285
#define SYS_timerfd_settime 286
#define SYS_timerfd_gettime 287
#define SYS_signalfd4       289
#define SYS_eventfd2        290
#define SYS_dup3            292
#define SYS_inotify_init    253
#define SYS_inotify_init1   294
#define SYS_recvmmsg        299
#define SYS_syncfs          306
#define SYS_sendmmsg        307
#define SYS_setns           308
#define SYS_get_mempolicy   239
#define SYS_mbind           237
#define SYS_mlock2          325
#define SYS_getcpu          309
#define SYS_renameat2       316
#define SYS_seccomp         317
#define SYS_copy_file_range 326
#define SYS_statx           332
#define SYS_rseq            334
#define SYS_pidfd_send_signal 424
#define SYS_io_uring_setup  425
#define SYS_io_uring_enter  426
#define SYS_io_uring_register 427
#define SYS_pidfd_open      434
#define SYS_epoll_pwait2    441
#define SYS_futex_waitv     449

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
#define SYS_setpgid         109
#define SYS_getpgrp         111
#define SYS_setsid          112
#define SYS_getpgid         121
#define SYS_getsid          124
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
#define SYS_getrusage       98
#define SYS_sysinfo         99
#define SYS_times           100
#define SYS_getppid         110
#define SYS_readahead       187
#define SYS_preadv          295
#define SYS_pwritev         296
#define SYS_preadv2         327
#define SYS_pwritev2        328
#define SYS_close_range     436
#define SYS_openat2         437
#define SYS_faccessat2      439
#define SYS_utime           132
#define SYS_utimes          235
#define SYS_getgroups       115
#define SYS_setgroups       116
#define SYS_setreuid        113
#define SYS_setregid        114
#define SYS_getpriority     140
#define SYS_setpriority     141
#define SYS_clock_getres    229
#define SYS_time            201
#define SYS_settimeofday    164
#define SYS_getdents        78
#define SYS_capget          125
#define SYS_capset          126
#define SYS_sched_getparam  143
#define SYS_execveat        322
#define SYS_umask           95
#define SYS_creat           85
#define SYS_truncate        76
#define SYS_fchdir          81
#define SYS_fchmod          91
#define SYS_fchown          93
#define SYS_lchown          94
#define SYS_mknod           133
#define SYS_setresuid       117
#define SYS_getresuid       118
#define SYS_setresgid       119
#define SYS_getresgid       120
#define SYS_setfsuid        122
#define SYS_setfsgid        123
#define SYS_pause           34
#define SYS_sched_get_priority_max 146
#define SYS_sched_get_priority_min 147
#define SYS_fadvise64       221
#define SYS_sync_file_range 277
#define SYS_msync           26
#define SYS_syslog          103
#define SYS_sched_setparam  142
#define SYS_sched_setscheduler 144
#define SYS_sched_getscheduler 145
#define SYS_sched_rr_get_interval 148
#define SYS_sched_setattr   314
#define SYS_sched_getattr   315
#define SYS_ioprio_set      251
#define SYS_ioprio_get      252
#define SYS_restart_syscall 219
#define SYS_swapon          167
#define SYS_swapoff         168
#define SYS_adjtimex        159
#define SYS_clock_adjtime   305
#define SYS_clock_settime   227
#define SYS_sethostname     170
#define SYS_setdomainname   171
#define SYS_reboot          169
#define SYS_setxattr        188
#define SYS_lsetxattr       189
#define SYS_fsetxattr       190
#define SYS_getxattr        191
#define SYS_lgetxattr       192
#define SYS_fgetxattr       193
#define SYS_listxattr       194
#define SYS_llistxattr      195
#define SYS_flistxattr      196
#define SYS_removexattr     197
#define SYS_lremovexattr    198
#define SYS_fremovexattr    199
#define SYS_semget          64
#define SYS_semop           65
#define SYS_semctl          66
#define SYS_msgget          68
#define SYS_msgsnd          69
#define SYS_msgrcv          70
#define SYS_msgctl          71
#define SYS_semtimedop      220
#define SYS_ustat           136
#define SYS_sysfs           139
#define SYS_acct            163
#define SYS_quotactl        179
#define SYS_set_mempolicy   238
#define SYS_mq_open         240
#define SYS_mq_unlink       241
#define SYS_mq_timedsend    242
#define SYS_mq_timedreceive 243
#define SYS_mq_notify       244
#define SYS_mq_getsetattr   245
int64_t sys_mq_open(struct process *p, uint64_t name, uint64_t oflag, uint64_t mode, uint64_t attr);
int64_t sys_mq_unlink(struct process *p, uint64_t name);
int64_t sys_mq_timedsend(struct process *p, uint64_t fd, uint64_t msg, uint64_t len, uint64_t prio,
                         uint64_t abs_timeout);
int64_t sys_mq_timedreceive(struct process *p, uint64_t fd, uint64_t msg, uint64_t len,
                            uint64_t prio, uint64_t abs_timeout);
int64_t sys_mq_notify(struct process *p, uint64_t fd, uint64_t sevp);
int64_t sys_mq_getsetattr(struct process *p, uint64_t fd, uint64_t newattr, uint64_t oldattr);
void mq_desc_release(void *obj);
int mq_poll_mask(struct open_file_desc *ofd);
int64_t sys_ustat(struct process *p, uint64_t dev, uint64_t ubuf);
int64_t sys_sysfs(struct process *p, uint64_t option, uint64_t a1, uint64_t a2);
int64_t sys_acct(struct process *p, uint64_t filename);
int64_t sys_quotactl(struct process *p, uint64_t cmd, uint64_t special, uint64_t id, uint64_t addr);
int64_t sys_set_mempolicy(struct process *p, uint64_t mode, uint64_t nmask, uint64_t maxnode);
int64_t sys_sysv_ipc(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3,
                     uint64_t a4, uint64_t a5);
#define SYS_membarrier      324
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
#define SYS_getrlimit        97
#define SYS_setrlimit       160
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
/* Настенное время (UTC, нс от эпохи). Без RTC - аптайм. */
uint64_t sys_realtime_ns(void);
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

/* Место для региона mmap: hint или свободный кусок вниз от mmap_next. */
int64_t map_place(struct process *p, uint64_t addr, uint64_t need,
                  uint64_t flags, uint64_t *va_out);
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
int64_t sys_sendmmsg(struct process *p, uint64_t fd, uint64_t vec, uint64_t vlen, uint64_t flags);
int64_t sys_recvmmsg(struct process *p, uint64_t fd, uint64_t vec, uint64_t vlen, uint64_t flags, uint64_t timeout);
int64_t sys_pselect6(struct process *p, uint64_t nfds, uint64_t readfds,
                     uint64_t writefds, uint64_t exceptfds, uint64_t ts_addr,
                     uint64_t sigdesc);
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
/* SysV SHM (sys_shm.c): сегменты поверх memfd_obj. */
int64_t sys_shmget(struct process *p, uint64_t key, uint64_t size, uint64_t flg);
int64_t sys_shmat(struct process *p, uint64_t id, uint64_t addr, uint64_t flg);
int64_t sys_shmctl(struct process *p, uint64_t id, uint64_t cmd, uint64_t buf);
int64_t sys_shmdt(struct process *p, uint64_t addr);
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


/* Сигналы (sys_signals.c). */
int64_t sys_rt_sigaction(struct process *p, uint64_t signum, uint64_t act,
                         uint64_t oact, uint64_t sigsetsize);
int64_t sys_rt_sigprocmask(struct process *p, thread_t *cur, uint64_t how,
                           uint64_t set_addr, uint64_t oset_addr,
                           uint64_t sigsetsize);
int64_t sys_rt_sigreturn(struct process *p, thread_t *cur,
                         struct syscall_regs *regs);
int64_t sys_rt_sigpending(struct process *p, thread_t *cur, uint64_t set_addr,
                          uint64_t sigsetsize);
int64_t sys_rt_sigsuspend(struct process *p, thread_t *cur, uint64_t mask_addr,
                          uint64_t sigsetsize);
int64_t sys_rt_sigtimedwait(struct process *p, thread_t *cur, uint64_t set_addr,
                            uint64_t info_addr, uint64_t timeout_addr,
                            uint64_t sigsetsize);
int64_t sys_rt_sigqueueinfo(struct process *p, uint64_t pid, uint64_t signo,
                            uint64_t info_addr);
int64_t sys_getpgid(struct process *p, uint64_t pid);
int64_t sys_getpgrp(struct process *p);
int64_t sys_getsid(struct process *p, uint64_t pid);
int64_t sys_setsid(struct process *p);
int64_t sys_setpgid(struct process *p, uint64_t pid, uint64_t pgid);
int64_t sys_kill_pid(struct process *p, thread_t *cur, uint64_t pid,
                     uint64_t signo, int si_code, uint64_t si_value);
int64_t sys_sigaltstack(struct process *p, uint64_t ss_addr, uint64_t oss_addr);
int signal_pending_unblocked(thread_t *cur);
int signal_interruptible(thread_t *cur);
void signal_deliver_syscall_exit(struct process *p, thread_t *cur,
                                 struct syscall_regs *regs, int64_t ret,
                                 uint64_t nr);
void signal_send_to_process(struct process *target, int signo, int si_code,
                            uint64_t si_value, uint32_t sender_uid,
                            uint32_t sender_pid);
int signal_default_action(int signo); /* 0 ignore, 1 term, 2 stop, 3 cont, 4 core */
bool signal_is_fatal_default(struct process *p, int signo);
void signal_terminate_process(struct process *p, thread_t *self, int signo);
void signal_reset_on_exec(struct process *p);
void signal_timers_tick(thread_t *cur);
/* AF_UNIX (sys_unixsock.c). */
int64_t sys_unix_socket(struct process *p, uint64_t type, uint64_t flags);
int64_t sys_unix_bind(struct process *p, uint64_t fd, uint64_t addr,
                      uint64_t len);
int64_t sys_unix_connect(struct process *p, uint64_t fd, uint64_t addr,
                         uint64_t len);
int64_t sys_unix_listen(struct process *p, uint64_t fd, uint64_t backlog);
int64_t sys_unix_accept(struct process *p, uint64_t fd, uint64_t addr,
                        uint64_t len_addr, uint64_t flags);
int64_t sys_unix_sendto(struct process *p, uint64_t fd, uint64_t buf,
                        uint64_t len, uint64_t flags, uint64_t addr,
                        uint64_t addrlen);
int64_t sys_unix_recvfrom(struct process *p, uint64_t fd, uint64_t buf,
                          uint64_t len, uint64_t flags, uint64_t addr,
                          uint64_t addrlen_addr);
int64_t sys_unix_socketpair(struct process *p, uint64_t type, uint64_t sv);
int64_t unix_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count);
int64_t unix_write_ofd(struct open_file_desc *ofd, const void *buf,
                       uint64_t count);
short unix_poll_ofd(struct open_file_desc *ofd, short want);
/* Прочее lx (sys_extra.c). */
int64_t sys_at_common(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                      uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);
int64_t sys_timerfd_create(struct process *p, uint64_t clockid, uint64_t flags);
int64_t sys_timerfd_settime(struct process *p, uint64_t fd, uint64_t flags,
                            uint64_t new_addr, uint64_t old_addr);
int64_t sys_timerfd_gettime(struct process *p, uint64_t fd, uint64_t buf);
int64_t sys_eventfd2(struct process *p, uint64_t initval, uint64_t flags);
int64_t sys_signalfd4(struct process *p, uint64_t fd, uint64_t mask_addr,
                      uint64_t sizemask, uint64_t flags);
int64_t sys_inotify_init1(struct process *p, uint64_t flags);
int64_t sys_inotify_add_watch(struct process *p, uint64_t fd, uint64_t path_addr,
                              uint64_t mask);
int64_t sys_inotify_rm_watch(struct process *p, uint64_t fd, uint64_t wd);
void inotify_notify_path(const char *abspath, uint32_t mask);
int64_t timerfd_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count);
int64_t eventfd_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count);
int64_t eventfd_write_ofd(struct open_file_desc *ofd, const void *buf,
                          uint64_t count);
int64_t signalfd_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count);
int64_t inotify_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count);
short timerfd_poll_ofd(struct open_file_desc *ofd);
short eventfd_poll_ofd(struct open_file_desc *ofd);
short signalfd_poll_ofd(struct open_file_desc *ofd);
short inotify_poll_ofd(struct open_file_desc *ofd);
int64_t sys_pidfd_open(struct process *p, uint64_t pid, uint64_t flags);
int64_t sys_pidfd_send_signal(struct process *p, uint64_t fd, uint64_t signo,
                              uint64_t info_addr, uint64_t flags);
short pidfd_poll_ofd(struct open_file_desc *ofd);
int64_t sys_sendfile(struct process *p, uint64_t out_fd, uint64_t in_fd,
                     uint64_t offset_addr, uint64_t count);
int64_t sys_splice(struct process *p, uint64_t fd_in, uint64_t off_in_addr,
                   uint64_t fd_out, uint64_t off_out_addr, uint64_t len,
                   uint64_t flags);
int64_t sys_tee(struct process *p, uint64_t fd_in, uint64_t fd_out,
                uint64_t len, uint64_t flags);
int64_t sys_vmsplice(struct process *p, uint64_t fd, uint64_t iov_addr,
                     uint64_t nr_segs, uint64_t flags);
int64_t sys_copy_file_range(struct process *p, uint64_t fd_in,
                            uint64_t off_in_addr, uint64_t fd_out,
                            uint64_t off_out_addr, uint64_t len,
                            uint64_t flags);
int64_t sys_fallocate(struct process *p, uint64_t fd, uint64_t mode,
                      uint64_t off, uint64_t len);
int64_t sys_statfs_common(struct process *p, uint64_t path_addr, uint64_t buf,
                          int which_fd, uint64_t fd);
int64_t sys_posix_timer(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                        uint64_t a3, uint64_t a4);
int64_t sys_itimer(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                   uint64_t a3);
int64_t sys_prctl(struct process *p, thread_t *cur, uint64_t option,
                  uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
int64_t sys_ptrace(struct process *p, thread_t *cur, uint64_t request,
                   uint64_t pid, uint64_t addr, uint64_t data);
int64_t seccomp_check(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                      uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6);
int64_t sys_seccomp(struct process *p, uint64_t operation, uint64_t flags,
                    uint64_t args_addr);
int64_t sys_mount_family(struct process *p, uint64_t nr, uint64_t a1,
                         uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
void *futex_wait_attach(struct process *p, thread_t *cur, const uint64_t *uaddrs,
                        int n);
bool futex_wait_woken(void *handle);
void futex_wait_detach(void *handle);
short fd_poll_raw_pub(struct process *p, int fd, short want, bool *bad);
int64_t sys_futex_waitv(struct process *p, thread_t *cur, uint64_t waiters_addr,
                        uint64_t nr_futexes, uint64_t flags,
                        uint64_t timeout_addr, uint64_t clockid);
int64_t sys_epoll_pwait2(struct process *p, uint64_t epfd, uint64_t events,
                         uint64_t maxevents, uint64_t timeout_addr,
                         uint64_t sigmask);
/* io_uring + AIO (sys_iouring.c). */
int64_t sys_io_uring_setup(struct process *p, uint64_t entries, uint64_t params_addr);
int64_t sys_io_uring_enter(struct process *p, uint64_t fd, uint64_t to_submit,
                           uint64_t min_complete, uint64_t flags,
                           uint64_t sig_addr);
int64_t sys_io_uring_register(struct process *p, uint64_t fd, uint64_t opcode,
                              uint64_t arg_addr, uint64_t nr_args);
int64_t sys_io_setup(struct process *p, uint64_t nr_events, uint64_t ctx_addr);
int64_t sys_io_destroy(struct process *p, uint64_t ctx_addr);
int64_t sys_io_submit(struct process *p, uint64_t ctx_addr, uint64_t nr,
                      uint64_t iocb_addr);
int64_t sys_io_getevents(struct process *p, uint64_t ctx_addr, uint64_t min_nr,
                         uint64_t nr, uint64_t events_addr, uint64_t timeout_addr);
int64_t sys_io_cancel(struct process *p, uint64_t ctx_addr, uint64_t iocb_addr,
                      uint64_t event_addr);
short iouring_poll_ofd(struct open_file_desc *ofd);
extern void extra_ofd_release_impl(int kind, void *obj);
int64_t unix_sendto_buf(struct process *p, struct open_file_desc *ofd,
                        const void *kbuf, uint64_t len, uint64_t addr,
                        uint64_t addrlen);
/* SCM_RIGHTS варианты: send забирает владение массивом OFD (ссылки уже
 * взяты вызывающим), recv возвращает принятые OFD (владение - у вызывающего). */
int64_t unix_sendto_buf_scm(struct process *p, struct open_file_desc *ofd,
                            const void *kbuf, uint64_t len, uint64_t addr,
                            uint64_t addrlen, struct open_file_desc **fds,
                            int nfds);
int64_t unix_recv_buf(struct process *p, struct open_file_desc *ofd, void *kbuf,
                      uint64_t len, uint64_t flags, char from_out[108]);
int64_t unix_recv_buf_scm(struct process *p, struct open_file_desc *ofd,
                          void *kbuf, uint64_t len, uint64_t flags,
                          char from_out[108],
                          struct open_file_desc ***out_fds, int *out_nfds);
int64_t sys_unix_shutdown(struct process *p, uint64_t fd, uint64_t how);
int64_t sys_unix_getsockname(struct process *p, uint64_t fd, uint64_t addr_addr,
                             uint64_t len_addr, bool peer);

/* уровень lx, часть 2 (sys_extra.c). */
int64_t sys_mincore(struct process *p, uint64_t addr, uint64_t len,
                    uint64_t vec_addr);
int64_t sys_flock(struct process *p, uint64_t fd, uint64_t op);
int64_t sys_statx(struct process *p, uint64_t dirfd, uint64_t path_addr,
                  uint64_t flags, uint64_t mask, uint64_t buf_addr);
int64_t sys_newfstatat(struct process *p, uint64_t dirfd, uint64_t path_addr,
                       uint64_t buf_addr, uint64_t flags);
int64_t ofd_read_kernel(struct process *p, struct open_file_desc *ofd,
                        void *kbuf, uint64_t count, int64_t pos_override);
int64_t ofd_write_kernel(struct process *p, struct open_file_desc *ofd,
                         const void *kbuf, uint64_t count, int64_t pos_override);
int64_t pipe_peek_ofd(struct open_file_desc *ofd, void *buf, uint64_t count);
int64_t sys_clock_nanosleep(struct process *p, uint64_t clockid, uint64_t flags,
                            uint64_t req_addr, uint64_t rem_addr);
int64_t sys_unshare(struct process *p, uint64_t flags);
int64_t sys_setns(struct process *p, uint64_t fd, uint64_t nstype);
int64_t sys_sched_affinity(struct process *p, thread_t *cur, uint64_t nr,
                           uint64_t pid, uint64_t size, uint64_t mask_addr);
int64_t sys_getcpu(struct process *p, uint64_t cpu_addr, uint64_t node_addr,
                   uint64_t tcache_addr);
int64_t sys_rseq(struct process *p, thread_t *cur, uint64_t addr, uint64_t len,
                 uint64_t flags, uint64_t sig);
int64_t sys_set_robust_list(struct process *p, thread_t *cur, uint64_t head,
                            uint64_t len);
int64_t sys_get_robust_list(struct process *p, thread_t *cur, uint64_t pid,
                            uint64_t head_addr, uint64_t len_addr);
int64_t sys_personality(struct process *p, uint64_t value);
int64_t sys_mlock_family(struct process *p, uint64_t nr, uint64_t a1, uint64_t a2,
                         uint64_t a3);
int64_t sys_get_mempolicy(struct process *p, uint64_t mode_addr,
                          uint64_t nodemask_addr, uint64_t maxnode,
                          uint64_t node, uint64_t flags);
void ptrace_syscall_stop_hook(struct process *p, thread_t *cur,
                              struct syscall_regs *regs, bool entry,
                              int64_t ret);
void extra_timers_tick(thread_t *cur);
int64_t sys_mmap_iouring(struct process *p, struct open_file_desc *ofd,
                         uint64_t addr, uint64_t len, uint64_t prot,
                         uint64_t flags, uint64_t offset);

#endif