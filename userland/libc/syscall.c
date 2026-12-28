#include <syscall.h>
#include <unistd.h>
#include <stdarg.h>

int errno;

static long wrap(long ret)
{
    if (ret < 0 && ret > -4096) {
        errno = (int)(-ret);
        return -1;
    }
    return ret;
}

ssize_t read(int fd, void *buf, size_t count)
{
    return wrap(__syscall3(SYS_read, fd, (long)(uintptr_t)buf, (long)count));
}

ssize_t write(int fd, const void *buf, size_t count)
{
    return wrap(__syscall3(SYS_write, fd, (long)(uintptr_t)buf, (long)count));
}

int open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    return (int)wrap(__syscall3(SYS_open, (long)(uintptr_t)path, flags,
                                (long)mode));
}

int close(int fd)
{
    return (int)wrap(__syscall1(SYS_close, fd));
}

off_t lseek(int fd, off_t offset, int whence)
{
    return wrap(__syscall3(SYS_lseek, fd, offset, whence));
}

int fstat(int fd, struct stat *buf)
{
    return (int)wrap(__syscall2(SYS_fstat, fd, (long)(uintptr_t)buf));
}

int stat(const char *path, struct stat *buf)
{
    return (int)wrap(__syscall2(SYS_stat, (long)(uintptr_t)path,
                                (long)(uintptr_t)buf));
}

int lstat(const char *path, struct stat *buf)
{
    return (int)wrap(__syscall2(SYS_lstat, (long)(uintptr_t)path,
                                (long)(uintptr_t)buf));
}

int access(const char *path, int mode)
{
    return (int)wrap(__syscall2(SYS_access, (long)(uintptr_t)path, mode));
}

int mkdir(const char *path, mode_t mode)
{
    return (int)wrap(__syscall2(SYS_mkdir, (long)(uintptr_t)path, mode));
}

int rmdir(const char *path)
{
    return (int)wrap(__syscall1(SYS_rmdir, (long)(uintptr_t)path));
}

int unlink(const char *path)
{
    return (int)wrap(__syscall1(SYS_unlink, (long)(uintptr_t)path));
}

int rename(const char *oldp, const char *newp)
{
    return (int)wrap(__syscall2(SYS_rename, (long)(uintptr_t)oldp,
                                (long)(uintptr_t)newp));
}

int link(const char *oldp, const char *newp)
{
    return (int)wrap(__syscall2(SYS_link, (long)(uintptr_t)oldp,
                                (long)(uintptr_t)newp));
}

int symlink(const char *target, const char *linkpath)
{
    return (int)wrap(__syscall2(SYS_symlink, (long)(uintptr_t)target,
                                (long)(uintptr_t)linkpath));
}

ssize_t readlink(const char *path, char *buf, size_t bufsiz)
{
    return wrap(__syscall3(SYS_readlink, (long)(uintptr_t)path,
                           (long)(uintptr_t)buf, (long)bufsiz));
}

int chdir(const char *path)
{
    return (int)wrap(__syscall1(SYS_chdir, (long)(uintptr_t)path));
}

char *getcwd(char *buf, size_t size)
{
    long r = __syscall2(SYS_getcwd, (long)(uintptr_t)buf, (long)size);
    if (r < 0) {
        errno = (int)(-r);
        return NULL;
    }
    return buf;
}

int chmod(const char *path, mode_t mode)
{
    return (int)wrap(__syscall2(SYS_chmod, (long)(uintptr_t)path, mode));
}

int chown(const char *path, uid_t owner, gid_t group)
{
    return (int)wrap(__syscall3(SYS_chown, (long)(uintptr_t)path, owner,
                                group));
}

int ftruncate(int fd, off_t length)
{
    (void)fd;
    (void)length;
    errno = ENOSYS;
    return -1;
}

int sync(void)
{
    return (int)wrap(__syscall0(SYS_sync));
}

int kill(pid_t pid, int sig)
{
    (void)sig;
    return (int)wrap(__syscall2(SYS_kill, pid, sig));
}

int dup(int oldfd)
{
    return (int)wrap(__syscall1(SYS_dup, oldfd));
}

int dup2(int oldfd, int newfd)
{
    return (int)wrap(__syscall2(SYS_dup2, oldfd, newfd));
}

int fcntl(int fd, int cmd, ...)
{
    long arg = 0;
    if (cmd == F_SETFL || cmd == F_DUPFD) {
        va_list ap;
        va_start(ap, cmd);
        arg = va_arg(ap, long);
        va_end(ap);
    }
    return (int)wrap(__syscall3(SYS_fcntl, fd, cmd, arg));
}

int ioctl(int fd, unsigned long request, ...)
{
    long arg = 0;
    va_list ap;
    va_start(ap, request);
    arg = va_arg(ap, long);
    va_end(ap);
    return (int)wrap(__syscall3(SYS_ioctl, fd, (long)request, arg));
}

pid_t getpid(void)
{
    return (pid_t)__syscall0(SYS_getpid);
}

pid_t gettid(void)
{
    return (pid_t)__syscall0(SYS_gettid);
}

uid_t getuid(void)
{
    return (uid_t)__syscall0(SYS_getuid);
}

uid_t geteuid(void)
{
    return (uid_t)__syscall0(SYS_geteuid);
}

gid_t getgid(void)
{
    return (gid_t)__syscall0(SYS_getgid);
}

gid_t getegid(void)
{
    return (gid_t)__syscall0(SYS_getegid);
}

int setuid(uid_t uid)
{
    return (int)wrap(__syscall1(SYS_setuid, uid));
}

int setgid(gid_t gid)
{
    return (int)wrap(__syscall1(SYS_setgid, gid));
}

int sched_yield(void)
{
    return (int)wrap(__syscall0(SYS_sched_yield));
}

int clock_gettime(int clk_id, struct timespec *tp)
{
    return (int)wrap(__syscall2(SYS_clock_gettime, clk_id,
                                (long)(uintptr_t)tp));
}

int gettimeofday(struct timeval *tv, void *tz)
{
    return (int)wrap(__syscall2(SYS_gettimeofday, (long)(uintptr_t)tv,
                                (long)(uintptr_t)tz));
}

int nanosleep(const struct timespec *req, struct timespec *rem)
{
    return (int)wrap(__syscall2(SYS_nanosleep, (long)(uintptr_t)req,
                                (long)(uintptr_t)rem));
}

int arch_prctl(int code, void *addr)
{
    return (int)wrap(__syscall2(SYS_arch_prctl, code, (long)(uintptr_t)addr));
}

int uname(struct utsname *buf)
{
    return (int)wrap(__syscall1(SYS_uname, (long)(uintptr_t)buf));
}

pid_t fork(void)
{
    return (pid_t)wrap(__syscall0(SYS_fork));
}

int execve(const char *path, char *const argv[], char *const envp[])
{
    return (int)wrap(__syscall3(SYS_execve, (long)(uintptr_t)path,
                                (long)(uintptr_t)argv,
                                (long)(uintptr_t)envp));
}

pid_t wait4(pid_t pid, int *status, int options, void *rusage)
{
    (void)rusage;
    return (pid_t)wrap(__syscall4(SYS_wait4, pid, (long)(uintptr_t)status,
                                  options, 0));
}

void _exit(int status)
{
    __syscall1(SYS_exit, status);
    for (;;)
        __asm__ volatile("hlt");
}

void exit(int status)
{
    _exit(status);
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd,
           off_t offset)
{
    long r = __syscall6(SYS_mmap, (long)(uintptr_t)addr, (long)length, prot,
                        flags, fd, offset);
    if (r < 0 && r > -4096) {
        errno = (int)(-r);
        return (void *)-1;
    }
    return (void *)(uintptr_t)r;
}

int munmap(void *addr, size_t length)
{
    return (int)wrap(__syscall2(SYS_munmap, (long)(uintptr_t)addr,
                                (long)length));
}

int mprotect(void *addr, size_t len, int prot)
{
    return (int)wrap(__syscall3(SYS_mprotect, (long)(uintptr_t)addr,
                                (long)len, prot));
}

int brk(void *addr)
{
    long r = __syscall1(SYS_brk, (long)(uintptr_t)addr);
    return r < 0 ? -1 : 0;
}

void *sbrk(intptr_t increment)
{
    static void *cur;
    if (!cur) {
        long r = __syscall1(SYS_brk, 0);
        if (r < 0) {
            errno = ENOMEM;
            return (void *)-1;
        }
        cur = (void *)(uintptr_t)r;
    }
    void *old = cur;
    long r = __syscall1(SYS_brk, (long)(uintptr_t)((uint8_t *)cur + increment));
    if (r < 0) {
        errno = ENOMEM;
        return (void *)-1;
    }
    cur = (void *)(uintptr_t)r;
    return old;
}
