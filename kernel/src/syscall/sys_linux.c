/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - Linux ABI (расширение): сокеты поверх lwIP, epoll,
 * futex, clone/clone3, memfd_create + /dev/shm, pipe/pipe2, poll/select,
 * openat, readv/writev/pread/pwrite, getrandom, файловый mmap.
 * Номера и структуры - Linux x86-64; lwIP внутри со своей нумерацией
 * флагов, здесь переводим.
 */
#include <syscall/syscall.h>
#include <fs/vfs.h>
#include <mm/malloc.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <memory.h>
#include <string.h>
#include <errno.h>
#include <klog.h>
#include <lwip/sockets.h>
#include <scheduler/scheduler.h>
#include <services/globaltimeservice.h>

extern int ud_lwip_errno(void);

/* Linux POLL* биты (отличаются от lwIP!). */
#define LPOLLIN  0x0001
#define LPOLLPRI 0x0002
#define LPOLLOUT 0x0004
#define LPOLLERR 0x0008
#define LPOLLHUP 0x0010
#define LPOLLNVAL 0x0020

#define LMSG_PEEK     0x2
#define LMSG_TRUNC    0x20
#define LMSG_DONTWAIT 0x40
#define LMSG_WAITALL  0x100
#define LMSG_NOSIGNAL 0x4000
#define LMSG_MORE     0x8000
#define LMSG_OOB      0x1

/* Linux EPOLL* биты. */
#define EPOLLIN  0x001
#define EPOLLPRI 0x002
#define EPOLLOUT 0x004
#define EPOLLERR 0x008
#define EPOLLHUP 0x010
#define EPOLLET  0x80000000u
#define EPOLLONESHOT 0x40000000u
#define EPOLL_CLOEXEC_FLAG 02000000

#define AT_FDCWD_LINUX (-100)

static int lwip_err(void)
{
    int e = ud_lwip_errno();
    return e > 0 ? -e : -EIO;
}

static uint64_t deadline_after_ms(int64_t timeout_ms)
{
    if (timeout_ms < 0)
        return UINT64_MAX;
    return sched_get_time_ns() + (uint64_t)timeout_ms * 1000000ULL;
}

static bool past_deadline(uint64_t dl)
{
    return dl != UINT64_MAX && sched_get_time_ns() >= dl;
}

static uint64_t align_down_u(uint64_t v)
{
    return v & ~(PAGE_SIZE - 1);
}

static uint64_t align_up_u(uint64_t v)
{
    return (v + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
}

/* ------------------------------------------------------------------ */
/* Сокеты                                                                */
/* ------------------------------------------------------------------ */

static int sock_get(struct process *p, uint64_t fd,
                    struct open_file_desc **out)
{
    struct open_file_desc *ofd = p ? process_fd_get(p, (int)fd) : NULL;
    if (!ofd)
        return -EBADF;
    if (ofd->kind != OFD_KIND_SOCKET)
        return -ENOTSOCK;
    *out = ofd;
    return 0;
}

static int lwip_msg_flags(uint64_t linux_flags, bool nonblock_file)
{
    int f = 0;
    if (linux_flags & LMSG_PEEK)
        f |= MSG_PEEK;
    if (linux_flags & LMSG_WAITALL)
        f |= MSG_WAITALL;
    if (linux_flags & LMSG_OOB)
        f |= MSG_OOB;
    if (linux_flags & LMSG_DONTWAIT)
        f |= MSG_DONTWAIT;
    if (linux_flags & LMSG_NOSIGNAL)
        f |= MSG_NOSIGNAL;
    if (linux_flags & LMSG_MORE)
        f |= MSG_MORE;
    if (nonblock_file)
        f |= MSG_DONTWAIT;
    return f;
}

void sock_set_nonblock(struct open_file_desc *ofd, bool on)
{
    int val = on ? 1 : 0;
    lwip_ioctl(ofd->lwip_sock, FIONBIO, &val);
}

int64_t sock_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count)
{
    int fl = ((ofd->flags & O_NONBLOCK) ? MSG_DONTWAIT : 0);
    ssize_t n;
    if (count > 0x7FFFFFFFu)
        count = 0x7FFFFFFFu;
    n = lwip_recv(ofd->lwip_sock, buf, (size_t)count, fl);
    return n < 0 ? lwip_err() : (int64_t)n;
}

int64_t sock_write_ofd(struct open_file_desc *ofd, const void *buf,
                       uint64_t count)
{
    int fl = MSG_NOSIGNAL | ((ofd->flags & O_NONBLOCK) ? MSG_DONTWAIT : 0);
    ssize_t n;
    if (count > 0x7FFFFFFFu)
        count = 0x7FFFFFFFu;
    n = lwip_send(ofd->lwip_sock, buf, (size_t)count, fl);
    return n < 0 ? lwip_err() : (int64_t)n;
}

static struct open_file_desc *new_ofd(int kind)
{
    struct open_file_desc *ofd =
        (struct open_file_desc *)calloc(1, sizeof(*ofd));
    if (!ofd)
        return NULL;
    ofd->kind = kind;
    ofd->vfd = -1;
    ofd->lwip_sock = -1;
    ofd->refcount = 1;
    return ofd;
}

int64_t sys_socket(struct process *p, uint64_t domain, uint64_t type,
                   uint64_t protocol)
{
    int base = (int)(type & 0xF);
    bool nonblock = (type & SOCK_NONBLOCK_FLAG) != 0;
    bool cloexec = (type & SOCK_CLOEXEC_FLAG) != 0;
    int s;
    struct open_file_desc *ofd;
    if (domain == 1 /* AF_UNIX */)
        return sys_unix_socket(p, type, type);
    if (domain == 10) /* AF_INET6: LWIP_IPV6=0 */
        return -EAFNOSUPPORT;
    if (domain != 2) /* только AF_INET пока */
        return -EAFNOSUPPORT;
    if (base != 1 && base != 2 && base != 3 && base != 5)
        return -EPROTONOSUPPORT;
    s = lwip_socket((int)domain, base, (int)protocol);
    if (s < 0)
        return lwip_err();
    ofd = new_ofd(OFD_KIND_SOCKET);
    if (!ofd) {
        lwip_close(s);
        return -ENOMEM;
    }
    ofd->lwip_sock = s;
    ofd->flags = 02 /* O_RDWR */ | (nonblock ? O_NONBLOCK : 0) |
                 (cloexec ? OFD_CLOEXEC : 0);
    if (nonblock)
        sock_set_nonblock(ofd, true);
    int fd = process_fd_install(p, ofd);
    if (fd < 0) {
        process_ofd_release(ofd);
        return fd;
    }
    return fd;
}

void socket_obj_release(int lwip_sock)
{
    if (lwip_sock >= 0)
        lwip_close(lwip_sock);
}

/* Копирует sockaddr пользователя в кернельный буфер (<=128 байт). */
static int copy_sockaddr_from_user(struct process *p, uint64_t addr,
                                   uint64_t len, char *kbuf,
                                   uint32_t *out_len)
{
    uint16_t family = 0;
    uint64_t take;
    if (!addr || len < 2)
        return -EINVAL;
    if (sys_copy_from_user(p, &family, (const void *)(uintptr_t)addr, 2) != 0)
        return -EFAULT;
    if (family != 2) /* AF_INET; v6 отключён в lwIP */
        return -EAFNOSUPPORT;
    take = len > 128 ? 128 : len;
    if (sys_copy_from_user(p, kbuf, (const void *)(uintptr_t)addr,
                           (size_t)take) != 0)
        return -EFAULT;
    *out_len = (uint32_t)take;
    return 0;
}

static int copy_sockaddr_to_user(struct process *p, uint64_t addr,
                                 uint64_t len_addr, const char *kbuf,
                                 uint32_t actual)
{
    uint32_t want = actual;
    if (len_addr) {
        uint32_t user_len = 0;
        if (sys_copy_from_user(p, &user_len,
                               (const void *)(uintptr_t)len_addr, 4) != 0)
            return -EFAULT;
        if (want > user_len)
            want = user_len;
    }
    if (addr && want) {
        if (sys_copy_to_user(p, (void *)(uintptr_t)addr, kbuf, want) != 0)
            return -EFAULT;
    }
    if (len_addr) {
        if (sys_copy_to_user(p, (void *)(uintptr_t)len_addr, &actual,
                             4) != 0)
            return -EFAULT;
    }
    return 0;
}

int64_t sys_bind(struct process *p, uint64_t fd, uint64_t addr, uint64_t len)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) return sys_unix_bind(p, fd, addr, len); }
    struct open_file_desc *ofd;
    char kbuf[128];
    uint32_t klen = 0;
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    r = copy_sockaddr_from_user(p, addr, len, kbuf, &klen);
    if (r != 0)
        return r;
    if (lwip_bind(ofd->lwip_sock, (struct sockaddr *)kbuf, klen) != 0)
        return lwip_err();
    return 0;
}

int64_t sys_listen_sock(struct process *p, uint64_t fd, uint64_t backlog)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) return sys_unix_listen(p, fd, backlog); }
    struct open_file_desc *ofd;
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    if (lwip_listen(ofd->lwip_sock, (int)backlog) != 0)
        return lwip_err();
    return 0;
}

int64_t sys_connect(struct process *p, uint64_t fd, uint64_t addr,
                    uint64_t len)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) return sys_unix_connect(p, fd, addr, len); }
    struct open_file_desc *ofd;
    char kbuf[128];
    uint32_t klen = 0;
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    r = copy_sockaddr_from_user(p, addr, len, kbuf, &klen);
    if (r != 0)
        return r;
    if (lwip_connect(ofd->lwip_sock, (struct sockaddr *)kbuf, klen) != 0)
        return lwip_err();
    return 0;
}

int64_t sys_accept_sock(struct process *p, uint64_t fd, uint64_t addr,
                        uint64_t len_addr, uint64_t flags)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) return sys_unix_accept(p, fd, addr, len_addr, flags); }
    struct open_file_desc *ofd;
    char kbuf[128];
    socklen_t klen = sizeof(kbuf);
    int s;
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    s = lwip_accept(ofd->lwip_sock, addr ? (struct sockaddr *)kbuf : NULL,
                    addr ? &klen : NULL);
    if (s < 0)
        return lwip_err();
    if (addr) {
        r = copy_sockaddr_to_user(p, addr, len_addr, kbuf, klen);
        if (r != 0) {
            lwip_close(s);
            return r;
        }
    }
    struct open_file_desc *nofd = new_ofd(OFD_KIND_SOCKET);
    if (!nofd) {
        lwip_close(s);
        return -ENOMEM;
    }
    nofd->lwip_sock = s;
    nofd->flags = 02;
    if (flags & SOCK_NONBLOCK_FLAG) {
        nofd->flags |= O_NONBLOCK;
        sock_set_nonblock(nofd, true);
    }
    if (flags & SOCK_CLOEXEC_FLAG)
        nofd->flags |= OFD_CLOEXEC;
    int nfd = process_fd_install(p, nofd);
    if (nfd < 0) {
        process_ofd_release(nofd);
        return nfd;
    }
    return nfd;
}

int64_t sys_getsockname(struct process *p, uint64_t fd, uint64_t addr,
                        uint64_t len_addr, bool peer)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) return sys_unix_getsockname(p, fd, addr, len_addr, peer); }
    struct open_file_desc *ofd;
    char kbuf[128];
    socklen_t klen = sizeof(kbuf);
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    if (peer) {
        if (lwip_getpeername(ofd->lwip_sock, (struct sockaddr *)kbuf,
                             &klen) != 0)
            return lwip_err();
    } else {
        if (lwip_getsockname(ofd->lwip_sock, (struct sockaddr *)kbuf,
                             &klen) != 0)
            return lwip_err();
    }
    return copy_sockaddr_to_user(p, addr, len_addr, kbuf, klen);
}

int64_t sys_shutdown_sock(struct process *p, uint64_t fd, uint64_t how)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) return sys_unix_shutdown(p, fd, how); }
    struct open_file_desc *ofd;
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    if (lwip_shutdown(ofd->lwip_sock, (int)how) != 0)
        return lwip_err();
    return 0;
}

int64_t sys_setsockopt(struct process *p, uint64_t fd, uint64_t level,
                       uint64_t optname, uint64_t optval, uint64_t optlen)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) { (void)level; (void)optname; (void)optval; (void)optlen; return 0; } }
    struct open_file_desc *ofd;
    char kbuf[128];
    uint64_t take = optlen > sizeof(kbuf) ? sizeof(kbuf) : optlen;
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    if (optval && take) {
        if (sys_copy_from_user(p, kbuf, (const void *)(uintptr_t)optval,
                               (size_t)take) != 0)
            return -EFAULT;
    }
    if (lwip_setsockopt(ofd->lwip_sock, (int)level, (int)optname, kbuf,
                        (socklen_t)take) != 0)
        return lwip_err();
    return 0;
}

int64_t sys_getsockopt(struct process *p, uint64_t fd, uint64_t level,
                       uint64_t optname, uint64_t optval,
                       uint64_t optlen_addr)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) { (void)level; (void)optname; (void)optval; (void)optlen_addr; return 0; } }
    struct open_file_desc *ofd;
    char kbuf[128];
    uint32_t user_max = sizeof(kbuf);
    socklen_t klen = sizeof(kbuf);
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    if (optlen_addr) {
        if (sys_copy_from_user(p, &user_max,
                               (const void *)(uintptr_t)optlen_addr, 4) != 0)
            return -EFAULT;
        if (user_max > sizeof(kbuf))
            user_max = sizeof(kbuf);
    }
    klen = user_max;
    if (lwip_getsockopt(ofd->lwip_sock, (int)level, (int)optname, kbuf,
                        &klen) != 0)
        return lwip_err();
    uint32_t want = klen < user_max ? klen : user_max;
    if (optval && want) {
        if (sys_copy_to_user(p, (void *)(uintptr_t)optval, kbuf, want) != 0)
            return -EFAULT;
    }
    if (optlen_addr) {
        uint32_t out = klen;
        if (sys_copy_to_user(p, (void *)(uintptr_t)optlen_addr, &out, 4) != 0)
            return -EFAULT;
    }
    return 0;
}

int64_t sys_sendto(struct process *p, uint64_t fd, uint64_t buf, uint64_t len,
                   uint64_t flags, uint64_t addr, uint64_t addrlen)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) return sys_unix_sendto(p, fd, buf, len, flags, addr, addrlen); }
    struct open_file_desc *ofd;
    char kbuf[128];
    uint32_t klen = 0;
    ssize_t n;
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    if (len && !sys_user_range_ok(p, buf, len))
        return -EFAULT;
    if (addr) {
        r = copy_sockaddr_from_user(p, addr, addrlen, kbuf, &klen);
        if (r != 0)
            return r;
    }
    n = lwip_sendto(ofd->lwip_sock, (const void *)(uintptr_t)buf,
                    (size_t)len,
                    lwip_msg_flags(flags, (ofd->flags & O_NONBLOCK) != 0),
                    addr ? (struct sockaddr *)kbuf : NULL,
                    addr ? klen : 0);
    return n < 0 ? lwip_err() : (int64_t)n;
}

int64_t sys_recvfrom(struct process *p, uint64_t fd, uint64_t buf,
                     uint64_t len, uint64_t flags, uint64_t addr,
                     uint64_t addrlen_addr)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) return sys_unix_recvfrom(p, fd, buf, len, flags, addr, addrlen_addr); }
    struct open_file_desc *ofd;
    char kbuf[128];
    socklen_t klen = sizeof(kbuf);
    ssize_t n;
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    if (len && !sys_user_range_ok(p, buf, len))
        return -EFAULT;
    n = lwip_recvfrom(ofd->lwip_sock, (void *)(uintptr_t)buf, (size_t)len,
                      lwip_msg_flags(flags, (ofd->flags & O_NONBLOCK) != 0),
                      addr ? (struct sockaddr *)kbuf : NULL,
                      addr ? &klen : NULL);
    if (n < 0)
        return lwip_err();
    if (addr) {
        r = copy_sockaddr_to_user(p, addr, addrlen_addr, kbuf, klen);
        if (r != 0)
            return r;
    }
    return (int64_t)n;
}

/* Linux msghdr (56 байт): name, namelen, iov, iovlen, control, controllen,
   flags. Control (SCM_RIGHTS и пр.) пока не поддерживаем. */
struct linux_msghdr {
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t pad0;
    uint64_t msg_iov;
    uint64_t msg_iovlen;
    uint64_t msg_control;
    uint64_t msg_controllen;
    uint32_t msg_flags;
    uint32_t pad1;
};

struct linux_iovec {
    uint64_t iov_base;
    uint64_t iov_len;
};

static int64_t unix_sendmsg_impl(struct process *p, struct open_file_desc *ofd,
                                 uint64_t msg, uint64_t flags);
static int64_t unix_recvmsg_impl(struct process *p, struct open_file_desc *ofd,
                                 uint64_t msg, uint64_t flags);

int64_t sys_sendmsg(struct process *p, uint64_t fd, uint64_t msg,
                    uint64_t flags)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) return unix_sendmsg_impl(p, ufd, msg, flags); }
    struct open_file_desc *ofd;
    struct linux_msghdr mh;
    char kbuf[128];
    uint32_t klen = 0;
    uint64_t total = 0;
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    if (sys_copy_from_user(p, &mh, (const void *)(uintptr_t)msg,
                           sizeof(mh)) != 0)
        return -EFAULT;
    if (mh.msg_iovlen > 1024)
        return -EINVAL;
    if (mh.msg_name) {
        r = copy_sockaddr_from_user(p, mh.msg_name, mh.msg_namelen, kbuf,
                                    &klen);
        if (r != 0)
            return r;
    }
    for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
        struct linux_iovec iov;
        if (sys_copy_from_user(p, &iov,
                               (const void *)(uintptr_t)(mh.msg_iov +
                                                         i * sizeof(iov)),
                               sizeof(iov)) != 0)
            return total ? (int64_t)total : -EFAULT;
        if (!iov.iov_len)
            continue;
        if (!sys_user_range_ok(p, iov.iov_base, iov.iov_len))
            return total ? (int64_t)total : -EFAULT;
        ssize_t n = lwip_sendto(ofd->lwip_sock,
                                (const void *)(uintptr_t)iov.iov_base,
                                (size_t)iov.iov_len,
                                lwip_msg_flags(flags,
                                                 (ofd->flags & O_NONBLOCK) != 0),
                                (mh.msg_name && i == 0)
                                    ? (struct sockaddr *)kbuf
                                    : NULL,
                                (mh.msg_name && i == 0) ? klen : 0);
        if (n < 0)
            return total ? (int64_t)total : lwip_err();
        total += (uint64_t)n;
        if ((uint64_t)n < iov.iov_len)
            break;
    }
    return (int64_t)total;
}

int64_t sys_recvmsg(struct process *p, uint64_t fd, uint64_t msg,
                    uint64_t flags)
{
    { struct open_file_desc *ufd = process_fd_get(p, (int)fd); if (ufd && ufd->kind == OFD_KIND_UNXSOCK) return unix_recvmsg_impl(p, ufd, msg, flags); }
    struct open_file_desc *ofd;
    struct linux_msghdr mh;
    char kbuf[128];
    socklen_t klen = sizeof(kbuf);
    uint64_t total = 0;
    bool truncated = false;
    int r = sock_get(p, fd, &ofd);
    if (r != 0)
        return r;
    if (sys_copy_from_user(p, &mh, (const void *)(uintptr_t)msg,
                           sizeof(mh)) != 0)
        return -EFAULT;
    if (mh.msg_iovlen > 1024)
        return -EINVAL;
    for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
        struct linux_iovec iov;
        ssize_t n;
        if (sys_copy_from_user(p, &iov,
                               (const void *)(uintptr_t)(mh.msg_iov +
                                                         i * sizeof(iov)),
                               sizeof(iov)) != 0)
            return total ? (int64_t)total : -EFAULT;
        if (!iov.iov_len)
            continue;
        if (!sys_user_range_ok(p, iov.iov_base, iov.iov_len))
            return total ? (int64_t)total : -EFAULT;
        n = lwip_recvfrom(
            ofd->lwip_sock, (void *)(uintptr_t)iov.iov_base,
            (size_t)iov.iov_len,
            lwip_msg_flags(flags, (ofd->flags & O_NONBLOCK) != 0),
            (mh.msg_name && i == 0) ? (struct sockaddr *)kbuf : NULL,
            (mh.msg_name && i == 0) ? &klen : NULL);
        if (n < 0)
            return total ? (int64_t)total : lwip_err();
        total += (uint64_t)n;
        if ((uint64_t)n < iov.iov_len) {
            truncated = true;
            break;
        }
    }
    mh.msg_flags = truncated ? LMSG_TRUNC : 0;
    if (mh.msg_name && klen) {
        r = copy_sockaddr_to_user(p, mh.msg_name, 0, kbuf, klen);
        if (r != 0 && total == 0)
            return r;
        mh.msg_namelen = klen;
    }
    {
        uint64_t foff = offsetof(struct linux_msghdr, msg_flags);
        if (sys_copy_to_user(p,
                             (void *)(uintptr_t)(msg + foff + 4),
                             &mh.msg_namelen, 4) != 0)
            return -EFAULT;
        if (sys_copy_to_user(p, (void *)(uintptr_t)(msg + foff),
                             &mh.msg_flags, 4) != 0)
            return -EFAULT;
    }
    return (int64_t)total;
}

int64_t sys_socketpair(struct process *p, uint64_t domain, uint64_t type,
                       uint64_t protocol, uint64_t sv)
{
    (void)protocol;
    if (domain != 1 /* AF_UNIX */)
        return -EAFNOSUPPORT;
    return sys_unix_socketpair(p, type, sv);
}


/* SCM_RIGHTS: разобрать цепочку cmsghdr из control-буфера пользователя.
 * Возвращает массив OFD со взятыми ссылками (владение - у вызывающего) или
 * отрицательный errno. Не-SCM_RIGHTS cmsg пропускаются. */
#define SCM_MAX_FD_L 253
#define CMSG_ALIGN_L(n) (((n) + 7) & ~(uint64_t)7)

static int64_t scm_parse_rights(struct process *p, uint64_t control,
                                uint64_t controllen,
                                struct open_file_desc ***out_fds, int *out_n)
{
    uint64_t clen, off;
    uint8_t *cbuf;
    struct open_file_desc **arr = NULL;
    int n = 0, cap = 0;

    *out_fds = NULL;
    *out_n = 0;
    if (!control || controllen < 16)
        return 0;
    clen = controllen > (64ull << 10) ? (64ull << 10) : controllen;
    cbuf = (uint8_t *)malloc(clen ? clen : 1);
    if (!cbuf)
        return -ENOMEM;
    if (sys_copy_from_user(p, cbuf, (const void *)(uintptr_t)control, clen) != 0) {
        free(cbuf);
        return -EFAULT;
    }
    for (off = 0; off + 16 <= clen; ) {
        uint64_t cmsg_len;
        int level, type;
        memcpy(&cmsg_len, cbuf + off, 8);
        memcpy(&level, cbuf + off + 8, 4);
        memcpy(&type, cbuf + off + 12, 4);
        if (cmsg_len < 16 || off + cmsg_len > clen)
            break; /* битый хвост - дальше не парсим */
        if (level == 1 /* SOL_SOCKET */ && type == 1 /* SCM_RIGHTS */) {
            uint64_t nf = (cmsg_len - 16) / 4;
            uint64_t k;
            if (nf > SCM_MAX_FD_L || (uint64_t)n + nf > SCM_MAX_FD_L) {
                int i;
                for (i = 0; i < n; i++)
                    process_ofd_release(arr[i]);
                free(arr);
                free(cbuf);
                return -EINVAL;
            }
            for (k = 0; k < nf; k++) {
                int32_t fdnum;
                struct open_file_desc *fofd;
                memcpy(&fdnum, cbuf + off + 16 + k * 4, 4);
                fofd = process_fd_get(p, (int)fdnum);
                if (!fofd) {
                    int i;
                    for (i = 0; i < n; i++)
                        process_ofd_release(arr[i]);
                    free(arr);
                    free(cbuf);
                    return -EBADF;
                }
                if (n == cap) {
                    int ncap = cap ? cap * 2 : 16;
                    struct open_file_desc **na =
                        (struct open_file_desc **)realloc(arr, (size_t)ncap * sizeof(void *));
                    if (!na) {
                        int i;
                        for (i = 0; i < n; i++)
                            process_ofd_release(arr[i]);
                        free(arr);
                        free(cbuf);
                        return -ENOMEM;
                    }
                    arr = na;
                    cap = ncap;
                }
                fofd->refcount++;
                arr[n++] = fofd;
            }
        }
        off += CMSG_ALIGN_L(cmsg_len);
    }
    free(cbuf);
    *out_fds = arr;
    *out_n = n;
    return 0;
}

static void scm_drop_all(struct open_file_desc **arr, int n)
{
    int i;
    if (!arr)
        return;
    for (i = 0; i < n; i++)
        process_ofd_release(arr[i]);
    free(arr);
}

static int64_t unix_sendmsg_impl(struct process *p, struct open_file_desc *ofd,
                                 uint64_t msg, uint64_t flags)
{
    struct linux_msghdr mh;
    uint64_t total = 0;
    uint8_t *buf;
    uint64_t off = 0;
    int64_t r;
    struct open_file_desc **rfds = NULL;
    int nrfds = 0;
    (void)flags;
    if (sys_copy_from_user(p, &mh, (const void *)(uintptr_t)msg, sizeof(mh)) != 0)
        return -EFAULT;
    if (mh.msg_iovlen > 1024)
        return -EINVAL;
    r = scm_parse_rights(p, mh.msg_control, mh.msg_controllen, &rfds, &nrfds);
    if (r < 0)
        return r;
    for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
        struct linux_iovec iov;
        if (sys_copy_from_user(p, &iov, (const void *)(uintptr_t)(mh.msg_iov + i * sizeof(iov)), sizeof(iov)) != 0) {
            scm_drop_all(rfds, nrfds);
            return -EFAULT;
        }
        total += iov.iov_len;
    }
    if (total > (64ull << 20)) {
        scm_drop_all(rfds, nrfds);
        return -EINVAL;
    }
    buf = (uint8_t *)malloc(total ? total : 1);
    if (!buf) {
        scm_drop_all(rfds, nrfds);
        return -ENOMEM;
    }
    for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
        struct linux_iovec iov;
        if (sys_copy_from_user(p, &iov, (const void *)(uintptr_t)(mh.msg_iov + i * sizeof(iov)), sizeof(iov)) != 0) {
            free(buf);
            scm_drop_all(rfds, nrfds);
            return -EFAULT;
        }
        if (iov.iov_len &&
            sys_copy_from_user(p, buf + off, (const void *)(uintptr_t)iov.iov_base, iov.iov_len) != 0) {
            free(buf);
            scm_drop_all(rfds, nrfds);
            return -EFAULT;
        }
        off += iov.iov_len;
    }
    /* unix_sendto_buf_scm забирает владение rfds в обоих исходах. */
    r = unix_sendto_buf_scm(p, ofd, buf, total, mh.msg_name, mh.msg_namelen,
                            rfds, nrfds);
    free(buf);
    return r;
}

static int64_t unix_recvmsg_impl(struct process *p, struct open_file_desc *ofd,
                                 uint64_t msg, uint64_t flags)
{
    struct linux_msghdr mh;
    uint64_t total = 0;
    uint8_t *buf;
    int64_t n;
    uint64_t done = 0;
    char from[108];
    struct open_file_desc **rfds = NULL;
    int nrfds = 0;
    int had_fds = 0;
    uint32_t out_flags = 0;
    uint64_t out_controllen = 0;
    from[0] = 0;
    if (sys_copy_from_user(p, &mh, (const void *)(uintptr_t)msg, sizeof(mh)) != 0)
        return -EFAULT;
    if (mh.msg_iovlen > 1024)
        return -EINVAL;
    for (uint64_t i = 0; i < mh.msg_iovlen; i++) {
        struct linux_iovec iov;
        if (sys_copy_from_user(p, &iov, (const void *)(uintptr_t)(mh.msg_iov + i * sizeof(iov)), sizeof(iov)) != 0)
            return -EFAULT;
        total += iov.iov_len;
    }
    if (total > (64ull << 20))
        return -EINVAL;
    buf = (uint8_t *)malloc(total ? total : 1);
    if (!buf)
        return -ENOMEM;
    n = unix_recv_buf_scm(p, ofd, buf, total, flags, from, &rfds, &nrfds);
    if (n < 0) {
        free(buf);
        scm_drop_all(rfds, nrfds);
        return n;
    }
    for (uint64_t i = 0; i < mh.msg_iovlen && done < (uint64_t)n; i++) {
        struct linux_iovec iov;
        uint64_t chunk;
        if (sys_copy_from_user(p, &iov, (const void *)(uintptr_t)(mh.msg_iov + i * sizeof(iov)), sizeof(iov)) != 0) {
            free(buf);
            scm_drop_all(rfds, nrfds);
            return -EFAULT;
        }
        chunk = iov.iov_len < (uint64_t)n - done ? iov.iov_len : (uint64_t)n - done;
        if (chunk &&
            sys_copy_to_user(p, (void *)(uintptr_t)iov.iov_base, buf + done, chunk) != 0) {
            free(buf);
            scm_drop_all(rfds, nrfds);
            return -EFAULT;
        }
        done += chunk;
    }
    free(buf);

    /* SCM_RIGHTS: установить принятые OFD, собрать cmsg в control-буфер.
     * Буфер мал / EMFILE - лишние дескрипторы закрываем, MSG_CTRUNC в flags. */
    if (nrfds > 0) {
        int orig_n = nrfds;
        had_fds = 1;
        int fit = 0;
        int installed = 0;
        int32_t fdnums[SCM_MAX_FD_L];
        if (mh.msg_control && mh.msg_controllen >= 16) {
            uint64_t by_space = (mh.msg_controllen - 16) / 4;
            fit = by_space < (uint64_t)orig_n ? (int)by_space : orig_n;
        }
        while (installed < fit) {
            int nfd = process_fd_install(p, rfds[installed]);
            if (nfd < 0)
                break;
            fdnums[installed] = nfd;
            installed++;
        }
        for (int i = installed; i < orig_n; i++)
            process_ofd_release(rfds[i]);
        free(rfds);
        rfds = NULL;
        nrfds = 0;
        if (installed > 0) {
            uint8_t tmp[16 + SCM_MAX_FD_L * 4];
            uint64_t clen = 16 + (uint64_t)installed * 4;
            int lvl = 1, typ = 1;
            memset(tmp, 0, sizeof(tmp));
            memcpy(tmp + 0, &clen, 8);
            memcpy(tmp + 8, &lvl, 4);
            memcpy(tmp + 12, &typ, 4);
            memcpy(tmp + 16, fdnums, (size_t)installed * 4);
            if (sys_copy_to_user(p, (void *)(uintptr_t)mh.msg_control, tmp, clen) != 0)
                return -EFAULT;
        }
        if (installed < orig_n) {
            out_flags |= 0x8; /* MSG_CTRUNC */
            out_controllen = mh.msg_controllen;
        } else {
            out_controllen = CMSG_ALIGN_L(16 + (uint64_t)installed * 4);
        }
        {
            uint64_t coff = offsetof(struct linux_msghdr, msg_controllen);
            sys_copy_to_user(p, (void *)(uintptr_t)(msg + coff), &out_controllen, 8);
        }
    }
    /* msg_flags/msg_namelen: имя отправителя не заполняем (v1), namelen=0.
     * Без SCM controllen тоже обнуляем (Linux так делает). */
    {
        uint64_t foff = offsetof(struct linux_msghdr, msg_flags);
        uint64_t noff = offsetof(struct linux_msghdr, msg_namelen);
        uint32_t fl = out_flags;
        uint32_t zero32 = 0;
        sys_copy_to_user(p, (void *)(uintptr_t)(msg + foff), &fl, 4);
        sys_copy_to_user(p, (void *)(uintptr_t)(msg + noff), &zero32, 4);
        if (!had_fds) {
            uint64_t coff = offsetof(struct linux_msghdr, msg_controllen);
            uint64_t zero64 = 0;
            sys_copy_to_user(p, (void *)(uintptr_t)(msg + coff), &zero64, 8);
        }
    }
    (void)from;
    return n;
}

/* ------------------------------------------------------------------ */
/* Pipe                                                                */
/* ------------------------------------------------------------------ */

struct pipe_obj {
    uint8_t *buf;
    uint32_t cap;
    uint32_t head; /* чтение */
    uint32_t tail; /* запись */
    uint32_t count;
    int readers;
    int writers;
    int refs; /* OFD-концы */
};

struct pipe_end {
    struct pipe_obj *o;
    int write_end;
};

void pipe_obj_release(void *obj)
{
    struct pipe_end *e = (struct pipe_end *)obj;
    struct pipe_obj *o;
    if (!e)
        return;
    o = e->o;
    if (e->write_end)
        o->writers--;
    else
        o->readers--;
    free(e);
    if (--o->refs == 0) {
        free(o->buf);
        free(o);
    }
}

int64_t pipe_read_ofd(struct open_file_desc *ofd, void *buf, uint64_t count,
                      bool nonblock)
{
    struct pipe_end *e = (struct pipe_end *)ofd->obj;
    struct pipe_obj *o;
    uint64_t done = 0;
    if (!e || e->write_end)
        return -EBADF;
    o = e->o;
    while (done < count) {
        if (o->count > 0) {
            uint32_t chunk = o->cap - o->head;
            if (chunk > o->count)
                chunk = o->count;
            if (chunk > count - done)
                chunk = (uint32_t)(count - done);
            memcpy((uint8_t *)buf + done, o->buf + o->head, chunk);
            o->head = (o->head + chunk) % o->cap;
            o->count -= chunk;
            done += chunk;
            continue;
        }
        if (done > 0)
            break;
        if (o->writers == 0)
            return 0;
        if (nonblock)
            return -EAGAIN;
        sched_sleep_ms(1);
    }
    return (int64_t)done;
}

int64_t pipe_write_ofd(struct open_file_desc *ofd, const void *buf,
                       uint64_t count, bool nonblock)
{
    struct pipe_end *e = (struct pipe_end *)ofd->obj;
    struct pipe_obj *o;
    uint64_t done = 0;
    if (!e || !e->write_end)
        return -EBADF;
    o = e->o;
    while (done < count) {
        if (o->readers == 0)
            return done ? (int64_t)done : -EPIPE;
        if (o->count < o->cap) {
            uint32_t chunk = o->tail;
            uint32_t space = o->cap - o->count;
            uint32_t to_end = o->cap - o->tail;
            if (chunk > space)
                chunk = space;
            if (chunk > to_end)
                chunk = to_end;
            if (chunk > count - done)
                chunk = (uint32_t)(count - done);
            memcpy(o->buf + o->tail, (const uint8_t *)buf + done, chunk);
            o->tail = (o->tail + chunk) % o->cap;
            o->count += chunk;
            done += chunk;
            continue;
        }
        if (done > 0)
            break;
        if (nonblock)
            return -EAGAIN;
        sched_sleep_ms(1);
    }
    return (int64_t)done;
}

int64_t sys_pipe2(struct process *p, uint64_t pipefd_addr, uint64_t flags)
{
    struct pipe_obj *o;
    int fds[2];
    uint32_t flags_ofd = 0;
    if (!sys_user_range_ok(p, pipefd_addr, 8))
        return -EFAULT;
    o = (struct pipe_obj *)calloc(1, sizeof(*o));
    if (!o)
        return -ENOMEM;
    o->cap = 65536;
    o->buf = (uint8_t *)malloc(o->cap);
    if (!o->buf) {
        free(o);
        return -ENOMEM;
    }
    o->readers = 1;
    o->writers = 1;
    o->refs = 2;
    if (flags & O_CLOEXEC)
        flags_ofd |= OFD_CLOEXEC;
    if (flags & O_NONBLOCK)
        flags_ofd |= O_NONBLOCK;
    for (int i = 0; i < 2; i++) {
        struct pipe_end *e =
            (struct pipe_end *)calloc(1, sizeof(*e));
        struct open_file_desc *ofd = new_ofd(OFD_KIND_PIPE);
        if (!e || !ofd) {
            if (e)
                free(e);
            if (ofd)
                process_ofd_release(ofd);
            /* откат уже установленных концов */
            for (int j = 0; j < i; j++)
                process_fd_close(p, fds[j]);
            if (o->refs == 2) {
                free(o->buf);
                free(o);
            }
            return -ENOMEM;
        }
        e->o = o;
        e->write_end = i;
        ofd->obj = e;
        ofd->flags = (i ? 01 : 00) | flags_ofd; /* O_WRONLY конец записи */
        fds[i] = process_fd_install(p, ofd);
        if (fds[i] < 0) {
            process_ofd_release(ofd);
            for (int j = 0; j < i; j++)
                process_fd_close(p, fds[j]);
            return fds[i];
        }
    }
    if (sys_copy_to_user(p, (void *)(uintptr_t)pipefd_addr, fds, 8) != 0) {
        process_fd_close(p, fds[0]);
        process_fd_close(p, fds[1]);
        return -EFAULT;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Готовность fd: poll/select/epoll                                    */
/* ------------------------------------------------------------------ */

static short lwip_events_from_linux(short want)
{
    short ev = 0;
    if (want & LPOLLIN)
        ev |= POLLIN;
    if (want & LPOLLOUT)
        ev |= POLLOUT;
    if (want & LPOLLPRI)
        ev |= POLLPRI;
    return ev;
}

static short linux_revents_from_lwip(short rev)
{
    short out = 0;
    if (rev & POLLIN)
        out |= LPOLLIN;
    if (rev & POLLOUT)
        out |= LPOLLOUT;
    if (rev & POLLERR)
        out |= LPOLLERR;
    if (rev & POLLHUP)
        out |= LPOLLHUP;
    if (rev & POLLNVAL)
        out |= LPOLLNVAL;
    if (rev & POLLPRI)
        out |= LPOLLPRI;
    return out;
}

/* Сырая готовность в Linux-битах; -1 в *bad при отсутствии fd. */
static short fd_poll_raw(struct process *p, int fd, short want, bool *bad)
{
    struct open_file_desc *ofd;
    *bad = false;
    ofd = process_fd_get(p, fd);
    if (!ofd) {
        *bad = true;
        return 0;
    }
    switch (ofd->kind) {
    case OFD_KIND_VFS:
        if (ofd->file && ofd->file->f_op && ofd->file->f_op->poll)
            return (short)ofd->file->f_op->poll(ofd->file, (unsigned)want);
        return LPOLLIN | LPOLLOUT;
    case OFD_KIND_MEMFD:
    case OFD_KIND_FB:
    case OFD_KIND_DRM:
        return LPOLLIN | LPOLLOUT;
    case OFD_KIND_EPOLL:
        return LPOLLIN;
    case OFD_KIND_PIPE: {
        struct pipe_end *e = (struct pipe_end *)ofd->obj;
        struct pipe_obj *o = e ? e->o : NULL;
        short rev = 0;
        if (!o)
            return LPOLLERR;
        if (e->write_end) {
            if (o->readers == 0)
                rev |= LPOLLERR;
            else if (o->count < o->cap)
                rev |= LPOLLOUT;
        } else {
            if (o->count > 0)
                rev |= LPOLLIN;
            if (o->writers == 0)
                rev |= LPOLLHUP | LPOLLIN;
        }
        return rev;
    }
    case OFD_KIND_MQ: {
        int m = mq_poll_mask(ofd);
        short rv = 0;
        if (m & 1)
            rv |= LPOLLIN;
        if (m & 2)
            rv |= LPOLLOUT;
        return rv;
    }
    case OFD_KIND_TIMERFD:
        return timerfd_poll_ofd(ofd);
    case OFD_KIND_EVENTFD:
        return eventfd_poll_ofd(ofd);
    case OFD_KIND_SIGNALFD:
        return signalfd_poll_ofd(ofd);
    case OFD_KIND_INOTIFY:
        return inotify_poll_ofd(ofd);
    case OFD_KIND_PIDFD:
        return pidfd_poll_ofd(ofd);
    case OFD_KIND_IORING:
        return iouring_poll_ofd(ofd);
    case OFD_KIND_UNXSOCK:
        return unix_poll_ofd(ofd, want);
    case OFD_KIND_SOCKET: {
        struct pollfd pf;
        int r;
        pf.fd = ofd->lwip_sock;
        pf.events = lwip_events_from_linux(want);
        pf.revents = 0;
        r = lwip_poll(&pf, 1, 0);
        if (r < 0)
            return LPOLLERR;
        return linux_revents_from_lwip(pf.revents);
    }
    default:
        return LPOLLIN | LPOLLOUT;
    }
}

/* Публичная обёртка для io_uring POLL_ADD. */
short fd_poll_raw_pub(struct process *p, int fd, short want, bool *bad)
{
    return fd_poll_raw(p, fd, want, bad);
}

/* Сон на квант ожидания: если в наборе есть сокеты, спим в lwIP poll,
   иначе планировщику (переключение на готовые потоки обеспечено тиком). */
static void poll_sleep_slice(struct process *p, const int *fds,
                             const short *ev, int n, int slice_ms)
{
    struct pollfd pf[64];
    int cnt = 0;
    for (int i = 0; i < n && cnt < 64; i++) {
        struct open_file_desc *ofd = process_fd_get(p, fds[i]);
        if (ofd && ofd->kind == OFD_KIND_SOCKET) {
            pf[cnt].fd = ofd->lwip_sock;
            pf[cnt].events = lwip_events_from_linux(ev[i]);
            pf[cnt].revents = 0;
            cnt++;
        }
    }
    if (cnt > 0)
        lwip_poll(pf, (nfds_t)cnt, slice_ms);
    else
        sched_sleep_ms(slice_ms > 5 ? 5 : (uint64_t)slice_ms);
}

struct linux_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

int64_t sys_poll(struct process *p, uint64_t fds_addr, uint64_t nfds,
                 uint64_t timeout_ms_arg)
{
    int64_t timeout_ms = (int64_t)timeout_ms_arg;
    struct linux_pollfd *kf;
    uint64_t dl;
    if (nfds > 4096)
        return -EINVAL;
    if (nfds == 0) {
        if (timeout_ms > 0)
            sched_sleep_ms((uint64_t)timeout_ms);
        else if (timeout_ms < 0) {
            for (;;) {
                if (signal_interruptible(sched_get_current()))
                    return -EINTR;
                sched_sleep_ms(1000);
            }
        }
        return 0;
    }
    if (!sys_user_range_ok(p, fds_addr, nfds * sizeof(struct linux_pollfd)))
        return -EFAULT;
    kf = (struct linux_pollfd *)malloc(nfds * sizeof(*kf));
    if (!kf)
        return -ENOMEM;
    if (sys_copy_from_user(p, kf, (const void *)(uintptr_t)fds_addr,
                           nfds * sizeof(*kf)) != 0) {
        free(kf);
        return -EFAULT;
    }
    dl = deadline_after_ms(timeout_ms);
    for (;;) {
        int ready = 0;
        int *fds = (int *)malloc((nfds ? nfds : 1) * sizeof(int));
        short *ev = (short *)malloc((nfds ? nfds : 1) * sizeof(short));
        if (!fds || !ev) {
            free(fds);
            free(ev);
            free(kf);
            return -ENOMEM;
        }
        for (uint64_t i = 0; i < nfds; i++) {
            bool bad = false;
            short rev = 0;
            fds[i] = kf[i].fd;
            ev[i] = kf[i].events;
            if (kf[i].fd >= 0) {
                rev = fd_poll_raw(p, kf[i].fd, kf[i].events, &bad);
                if (bad)
                    rev = LPOLLNVAL;
                else
                    rev &= (kf[i].events | LPOLLERR | LPOLLHUP | LPOLLNVAL);
            }
            kf[i].revents = (int16_t)rev;
            if (rev)
                ready++;
        }
        if (ready > 0 || timeout_ms == 0 || past_deadline(dl)) {
            int r = sys_copy_to_user(p, (void *)(uintptr_t)fds_addr, kf,
                                     nfds * sizeof(*kf));
            free(fds);
            free(ev);
            free(kf);
            return r != 0 ? r : ready;
        }
        if (signal_interruptible(sched_get_current())) {
            free(fds);
            free(ev);
            free(kf);
            return -EINTR;
        }
        poll_sleep_slice(p, fds, ev, (int)nfds, 10);
        free(fds);
        free(ev);
    }
}

/* Подмена маски сигналов потока на время ожидания (ppoll/pselect6).
   SIGKILL и SIGSTOP блокировать нельзя. */
struct sigmask_swap {
    bool active;
    uint64_t old;
};

static int sigmask_swap_begin(struct process *p, uint64_t set_addr,
                              struct sigmask_swap *sw)
{
    sw->active = false;
    if (!set_addr)
        return 0;
    thread_t *ct = sched_get_current();
    if (!ct)
        return 0;
    uint64_t nm;
    if (sys_copy_from_user(p, &nm, (const void *)(uintptr_t)set_addr, 8) != 0)
        return -EFAULT;
    nm &= ~((1ULL << 8) | (1ULL << 18)); /* SIGKILL=9, SIGSTOP=19 */
    sw->old = ct->sig_blocked;
    ct->sig_blocked = nm;
    sw->active = true;
    return 0;
}

static void sigmask_swap_end(struct sigmask_swap *sw)
{
    if (!sw->active)
        return;
    thread_t *ct = sched_get_current();
    if (ct)
        ct->sig_blocked = sw->old;
    sw->active = false;
}

/* Ожидание -> миллисекунды, округление вверх. Огромные сроки ограничиваем
   (~34 года), чтобы не переполнить int64 при умножении на 1000. */
#define WAIT_MS_MAX (1LL << 40)

static int64_t wait_ms_from(int64_t sec, int64_t sub, int64_t sub_div)
{
    if (sec > (1LL << 30))
        return WAIT_MS_MAX;
    return sec * 1000 + (sub + sub_div - 1) / sub_div;
}

/* struct timespec {сек, нс}: NULL -> -1 (бесконечно), неверные поля -> EINVAL. */
static int user_timespec_ms(struct process *p, uint64_t addr, int64_t *ms)
{
    int64_t ts[2];
    if (!addr) {
        *ms = -1;
        return 0;
    }
    if (sys_copy_from_user(p, ts, (const void *)(uintptr_t)addr, 16) != 0)
        return -EFAULT;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL)
        return -EINVAL;
    *ms = wait_ms_from(ts[0], ts[1], 1000000);
    return 0;
}

/* struct timeval {сек, мкс}: NULL -> -1, неверные поля -> EINVAL. */
static int user_timeval_ms(struct process *p, uint64_t addr, int64_t *ms)
{
    int64_t tv[2];
    if (!addr) {
        *ms = -1;
        return 0;
    }
    if (sys_copy_from_user(p, tv, (const void *)(uintptr_t)addr, 16) != 0)
        return -EFAULT;
    if (tv[0] < 0 || tv[1] < 0 || tv[1] >= 1000000LL)
        return -EINVAL;
    *ms = wait_ms_from(tv[0], tv[1], 1000);
    return 0;
}

static int64_t ppoll_common(struct process *p, uint64_t fds, uint64_t nfds,
                             uint64_t ts_addr)
{
    int64_t ms = -1;
    int rt = user_timespec_ms(p, ts_addr, &ms);
    if (rt)
        return rt;
    return sys_poll(p, fds, nfds, (uint64_t)ms);
}

int64_t sys_ppoll(struct process *p, uint64_t fds, uint64_t nfds,
                  uint64_t ts_addr, uint64_t sigmask, uint64_t sigsetsize)
{
    if (sigmask && sigsetsize != 8) /* Linux: ядро принимает ровно 8 байт маски */
        return -EINVAL;
    struct sigmask_swap sw;
    int r = sigmask_swap_begin(p, sigmask, &sw);
    if (r)
        return r;
    int64_t res = ppoll_common(p, fds, nfds, ts_addr);
    sigmask_swap_end(&sw);
    return res;
}

/* select: Linux fd_set - битовая маска на 1024 fd. */
#define SEL_MAX_FDS 1024
#define SEL_WORDS (SEL_MAX_FDS / 64)

static bool sel_get(const uint64_t *set, int fd)
{
    return (set[fd / 64] >> (fd % 64)) & 1;
}

static void sel_set(uint64_t *set, int fd)
{
    set[fd / 64] |= 1ull << (fd % 64);
}

static int64_t select_loop(struct process *p, const uint64_t *in_r,
                           const uint64_t *in_w, const uint64_t *in_e,
                           int nfd, uint64_t dl, int64_t timeout_ms,
                           uint64_t readfds, uint64_t writefds,
                           uint64_t exceptfds, uint64_t tv_addr, int *fds,
                           short *ev, short *revs);

static int64_t select_common(struct process *p, uint64_t nfds, uint64_t readfds,
                             uint64_t writefds, uint64_t exceptfds,
                             uint64_t tv_addr, int64_t timeout_ms)
{
    uint64_t in_r[SEL_WORDS], in_w[SEL_WORDS], in_e[SEL_WORDS];
    uint64_t dl;
    int nfd;
    if (nfds > SEL_MAX_FDS)
        return -EINVAL;
    nfd = (int)nfds;
    memset(in_r, 0, sizeof(in_r));
    memset(in_w, 0, sizeof(in_w));
    memset(in_e, 0, sizeof(in_e));
    if (readfds) {
        if (sys_copy_from_user(p, in_r, (const void *)(uintptr_t)readfds,
                               sizeof(in_r)) != 0)
            return -EFAULT;
    }
    if (writefds) {
        if (sys_copy_from_user(p, in_w, (const void *)(uintptr_t)writefds,
                               sizeof(in_w)) != 0)
            return -EFAULT;
    }
    if (exceptfds) {
        if (sys_copy_from_user(p, in_e, (const void *)(uintptr_t)exceptfds,
                               sizeof(in_e)) != 0)
            return -EFAULT;
    }
    dl = deadline_after_ms(timeout_ms);
    {
        /* Кучи, не стек: кернельный стек потока всего 16 КБ. */
        int *fds = (int *)malloc(sizeof(int) * SEL_MAX_FDS);
        short *ev = (short *)malloc(sizeof(short) * SEL_MAX_FDS);
        short *revs = (short *)malloc(sizeof(short) * SEL_MAX_FDS);
        int64_t result;
        if (!fds || !ev || !revs) {
            free(fds);
            free(ev);
            free(revs);
            return -ENOMEM;
        }
        result = select_loop(p, in_r, in_w, in_e, nfd, dl, timeout_ms,
                             readfds, writefds, exceptfds, tv_addr, fds, ev,
                             revs);
        free(fds);
        free(ev);
        free(revs);
        return result;
    }
}

int64_t sys_select(struct process *p, uint64_t nfds, uint64_t readfds,
                   uint64_t writefds, uint64_t exceptfds, uint64_t tv_addr)
{
    int64_t timeout_ms = -1;
    int rt = user_timeval_ms(p, tv_addr, &timeout_ms);
    if (rt)
        return rt;
    return select_common(p, nfds, readfds, writefds, exceptfds, tv_addr, timeout_ms);
}

/* pselect6: struct timespec (сек, нс) и маска {ptr, size} на время ожидания. */
int64_t sys_pselect6(struct process *p, uint64_t nfds, uint64_t readfds,
                     uint64_t writefds, uint64_t exceptfds, uint64_t ts_addr,
                     uint64_t sigdesc)
{
    int64_t timeout_ms = -1;
    int rt = user_timespec_ms(p, ts_addr, &timeout_ms);
    if (rt)
        return rt;
    uint64_t desc[2] = {0, 0};
    uint64_t mask_addr = 0;
    if (sigdesc) {
        if (sys_copy_from_user(p, desc, (const void *)(uintptr_t)sigdesc, 16) != 0)
            return -EFAULT;
        mask_addr = desc[0];
        if (mask_addr && desc[1] != 8)
            return -EINVAL;
    }
    struct sigmask_swap sw;
    int r = sigmask_swap_begin(p, mask_addr, &sw);
    if (r)
        return r;
    int64_t res = select_common(p, nfds, readfds, writefds, exceptfds, 0, timeout_ms);
    sigmask_swap_end(&sw);
    return res;
}

static int64_t select_loop(struct process *p, const uint64_t *in_r,
                           const uint64_t *in_w, const uint64_t *in_e,
                           int nfd, uint64_t dl, int64_t timeout_ms,
                           uint64_t readfds, uint64_t writefds,
                           uint64_t exceptfds, uint64_t tv_addr, int *fds,
                           short *ev, short *revs)
{
    uint64_t out_r[SEL_WORDS], out_w[SEL_WORDS], out_e[SEL_WORDS];
    for (;;) {
        int ready = 0;
        int cnt = 0;
        memset(out_r, 0, sizeof(out_r));
        memset(out_w, 0, sizeof(out_w));
        memset(out_e, 0, sizeof(out_e));
        for (int fd = 0; fd < nfd; fd++) {
            short want = 0;
            if (sel_get(in_r, fd))
                want |= LPOLLIN | LPOLLPRI;
            if (sel_get(in_w, fd))
                want |= LPOLLOUT;
            if (sel_get(in_e, fd))
                want |= LPOLLERR;
            if (!want)
                continue;
            fds[cnt] = fd;
            ev[cnt] = want;
            revs[cnt] = 0;
            cnt++;
        }
        for (int i = 0; i < cnt; i++) {
            bool bad = false;
            short rev = fd_poll_raw(p, fds[i], ev[i], &bad);
            revs[i] = bad ? 0 : rev;
            if (bad)
                continue;
            if ((rev & (LPOLLIN | LPOLLPRI)) && sel_get(in_r, fds[i])) {
                sel_set(out_r, fds[i]);
                ready++;
            }
            if ((rev & LPOLLOUT) && sel_get(in_w, fds[i])) {
                sel_set(out_w, fds[i]);
                ready++;
            }
            if ((rev & LPOLLERR) && sel_get(in_e, fds[i])) {
                sel_set(out_e, fds[i]);
                ready++;
            }
        }
        if (ready > 0 || timeout_ms == 0 || past_deadline(dl)) {
            int r = 0;
            if (readfds)
                r = sys_copy_to_user(p, (void *)(uintptr_t)readfds, out_r,
                                     sizeof(out_r));
            if (r == 0 && writefds)
                r = sys_copy_to_user(p, (void *)(uintptr_t)writefds, out_w,
                                     sizeof(out_w));
            if (r == 0 && exceptfds)
                r = sys_copy_to_user(p, (void *)(uintptr_t)exceptfds, out_e,
                                     sizeof(out_e));
            if (r == 0 && tv_addr) {
                int64_t rem[2] = {0, 0};
                if (dl != UINT64_MAX) {
                    uint64_t now = sched_get_time_ns();
                    uint64_t left = dl > now ? dl - now : 0;
                    rem[0] = (int64_t)(left / 1000000000ull);
                    rem[1] = (int64_t)((left % 1000000000ull));
                }
                r = sys_copy_to_user(p, (void *)(uintptr_t)tv_addr, rem, 16);
            }
            return r != 0 ? r : ready;
        }
        if (signal_interruptible(sched_get_current()))
            return -EINTR;
        poll_sleep_slice(p, fds, ev, cnt, 10);
    }
}

/* ------------------------------------------------------------------ */
/* Epoll                                                               */
/* ------------------------------------------------------------------ */

#define EPOLL_MAX_ITEMS 256

struct epoll_item {
    int fd;
    uint32_t events;
    uint64_t data;
    int fired;    /* ET: уже сообщалось до спада готовности */
    int disabled; /* ONESHOT: до следующего MOD */
};

struct epoll_set {
    struct epoll_item items[EPOLL_MAX_ITEMS];
    int count;
};

void epoll_obj_release(void *obj)
{
    free((struct epoll_set *)obj);
}

int64_t sys_epoll_create(struct process *p, uint64_t flags)
{
    struct epoll_set *set =
        (struct epoll_set *)calloc(1, sizeof(*set));
    struct open_file_desc *ofd;
    if (!set)
        return -ENOMEM;
    ofd = new_ofd(OFD_KIND_EPOLL);
    if (!ofd) {
        free(set);
        return -ENOMEM;
    }
    ofd->obj = set;
    ofd->flags = (flags & EPOLL_CLOEXEC_FLAG) ? OFD_CLOEXEC : 0;
    int fd = process_fd_install(p, ofd);
    if (fd < 0) {
        process_ofd_release(ofd);
        return fd;
    }
    return fd;
}

int64_t sys_epoll_ctl(struct process *p, uint64_t epfd, uint64_t op,
                      uint64_t fd, uint64_t ev_addr)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)epfd);
    struct epoll_set *set;
    struct open_file_desc *target;
    uint32_t events = 0;
    uint64_t data = 0;
    int idx = -1;
    if (!ofd || ofd->kind != OFD_KIND_EPOLL)
        return -EBADF;
    set = (struct epoll_set *)ofd->obj;
    target = process_fd_get(p, (int)fd);
    if (!target)
        return -EBADF;
    if (target->kind == OFD_KIND_EPOLL)
        return -EINVAL; /* вложенные epoll не поддерживаем */
    for (int i = 0; i < set->count; i++)
        if (set->items[i].fd == (int)fd)
            idx = i;
    if (op == 1) { /* EPOLL_CTL_ADD */
        if (idx >= 0)
            return -EEXIST;
        if (set->count >= EPOLL_MAX_ITEMS)
            return -ENOSPC;
        if (!ev_addr)
            return -EFAULT;
        if (sys_copy_from_user(p, &events,
                               (const void *)(uintptr_t)ev_addr, 4) != 0)
            return -EFAULT;
        if (sys_copy_from_user(p, &data,
                               (const void *)(uintptr_t)(ev_addr + 4), 8) != 0)
            return -EFAULT;
        set->items[set->count].fd = (int)fd;
        set->items[set->count].events = events;
        set->items[set->count].data = data;
        set->items[set->count].fired = 0;
        set->items[set->count].disabled = 0;
        set->count++;
        return 0;
    }
    if (idx < 0)
        return -ENOENT;
    if (op == 2) { /* DEL */
        set->items[idx] = set->items[set->count - 1];
        set->count--;
        return 0;
    }
    if (op == 3) { /* MOD */
        if (!ev_addr)
            return -EFAULT;
        if (sys_copy_from_user(p, &events,
                               (const void *)(uintptr_t)ev_addr, 4) != 0)
            return -EFAULT;
        if (sys_copy_from_user(p, &data,
                               (const void *)(uintptr_t)(ev_addr + 4), 8) != 0)
            return -EFAULT;
        set->items[idx].events = events;
        set->items[idx].data = data;
        set->items[idx].fired = 0;
        set->items[idx].disabled = 0;
        return 0;
    }
    return -EINVAL;
}

static short epoll_want_from_events(uint32_t events)
{
    short want = LPOLLERR | LPOLLHUP;
    if (events & EPOLLIN)
        want |= LPOLLIN;
    if (events & EPOLLOUT)
        want |= LPOLLOUT;
    if (events & EPOLLPRI)
        want |= LPOLLPRI;
    return want;
}

static uint32_t epoll_events_from_raw(short rev)
{
    uint32_t ev = 0;
    if (rev & LPOLLIN)
        ev |= EPOLLIN;
    if (rev & LPOLLPRI)
        ev |= EPOLLPRI;
    if (rev & LPOLLOUT)
        ev |= EPOLLOUT;
    if (rev & LPOLLERR)
        ev |= EPOLLERR;
    if (rev & LPOLLHUP)
        ev |= EPOLLHUP;
    return ev;
}

int64_t sys_epoll_wait(struct process *p, uint64_t epfd, uint64_t events_addr,
                       uint64_t maxevents, uint64_t timeout_ms_arg,
                       uint64_t sigmask)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)epfd);
    struct epoll_set *set;
    int64_t timeout_ms = (int64_t)timeout_ms_arg;
    uint64_t dl;
    (void)sigmask;
    if (!ofd || ofd->kind != OFD_KIND_EPOLL)
        return -EBADF;
    set = (struct epoll_set *)ofd->obj;
    if (maxevents == 0 || maxevents > 1024)
        return -EINVAL;
    if (!sys_user_range_ok(p, events_addr, maxevents * 12))
        return -EFAULT;
    dl = deadline_after_ms(timeout_ms);
    for (;;) {
        int out = 0;
        int fds[EPOLL_MAX_ITEMS];
        short ev[EPOLL_MAX_ITEMS];
        for (int i = 0; i < set->count; i++) {
            struct epoll_item *it = &set->items[i];
            bool bad = false;
            short rev;
            uint32_t evbits;
            fds[i] = it->fd;
            ev[i] = epoll_want_from_events(it->events);
            rev = fd_poll_raw(p, it->fd, ev[i], &bad);
            if (bad) {
                evbits = EPOLLERR | EPOLLHUP;
            } else {
                evbits = epoll_events_from_raw(rev);
            }
            evbits &= it->events | EPOLLERR | EPOLLHUP;
            if (it->disabled) {
                if (!evbits)
                    it->fired = 0;
                continue;
            }
            if (!evbits) {
                it->fired = 0;
                continue;
            }
            if ((it->events & EPOLLET) && it->fired)
                continue;
            /* сообщаем */
            uint8_t rec[12];
            uint32_t e32 = evbits;
            uint64_t d64 = it->data;
            memcpy(rec, &e32, 4);
            memcpy(rec + 4, &d64, 8);
            if (sys_copy_to_user(p,
                                 (void *)(uintptr_t)(events_addr +
                                                     (uint64_t)out * 12),
                                 rec, 12) != 0)
                return out ? out : -EFAULT;
            out++;
            if (it->events & EPOLLONESHOT)
                it->disabled = 1;
            else
                it->fired = 1;
            if (out >= (int)maxevents)
                return out;
        }
        if (out > 0 || timeout_ms == 0 || past_deadline(dl))
            return out;
        if (signal_interruptible(sched_get_current()))
            return -EINTR;
        poll_sleep_slice(p, fds, ev, set->count, 5);
    }
}

/* ------------------------------------------------------------------ */
/* Futex                                                               */
/* ------------------------------------------------------------------ */

struct fw_node;
struct futex_waiter {
    thread_t *t;
    struct futex_waiter *next;
    struct fw_node *tag; /* futex_waitv: узел-владелец (NULL для FUTEX_WAIT) */
};

struct futex_obj {
    uint64_t key; /* физ. адрес слова (translate включает смещение) */
    struct futex_waiter *head;
    struct futex_obj *next;
};

static struct futex_obj *g_futexes;

static struct futex_obj *futex_find(uint64_t key, bool create)
{
    for (struct futex_obj *o = g_futexes; o; o = o->next)
        if (o->key == key)
            return o;
    if (!create)
        return NULL;
    struct futex_obj *o = (struct futex_obj *)calloc(1, sizeof(*o));
    if (!o)
        return NULL;
    o->key = key;
    o->next = g_futexes;
    g_futexes = o;
    return o;
}

/* Ключ и чтение слова; -EFAULT если адрес не mapped. */
static int futex_key_and_read(struct process *p, uint64_t uaddr,
                              uint64_t *key_out, uint32_t *val_out)
{
    uint64_t phys = process_translate(p, uaddr);
    void *kva;
    if (!phys)
        return -EFAULT;
    kva = process_kva(p, uaddr);
    if (!kva)
        return -EFAULT;
    *key_out = phys;
    *val_out = *(volatile uint32_t *)kva;
    return 0;
}

/* Узлы освобождает сам ждущий поток после пробуждения: иначе гонка
   с переиспользованием адреса узла другим waiter-ом. */
uint64_t futex_wake_seq; /* счётчик пробуждений futex (для futex_waitv) */

struct fw_node {
    struct futex_waiter w;
    struct futex_obj *obj;
    struct fw_node *next;
    bool woken;
};

static int futex_do_wake(struct futex_obj *o, int max)
{
    int woken = 0;
    futex_wake_seq++;
    while (o && o->head && woken < max) {
        struct futex_waiter *w = o->head;
        o->head = w->next;
        if (w->tag)
            w->tag->woken = true;
        sched_wake_thread(w->t);
        woken++;
    }
    return woken;
}

/* --- futex_waitv: регистрация настоящих waiter-узлов в futex-хэше --- */

static void fw_unlink_node(struct fw_node *nd)
{
    struct futex_obj *o = nd->obj;
    struct futex_waiter **pp;
    if (o) {
        pp = &o->head;
        while (*pp) {
            if (*pp == &nd->w) {
                *pp = nd->w.next;
                return;
            }
            pp = &(*pp)->next;
        }
    }
    for (o = g_futexes; o; o = o->next) {
        pp = &o->head;
        while (*pp) {
            if (*pp == &nd->w) {
                *pp = nd->w.next;
                return;
            }
            pp = &(*pp)->next;
        }
    }
}

void *futex_wait_attach(struct process *p, thread_t *cur, const uint64_t *uaddrs,
                        int n)
{
    struct fw_node *head = NULL;
    for (int i = 0; i < n; i++) {
        uint64_t phys = process_translate(p, uaddrs[i]);
        struct futex_obj *o;
        struct fw_node *nd;
        if (!phys) {
            futex_wait_detach(head);
            return NULL;
        }
        o = futex_find(phys, true);
        if (!o) {
            futex_wait_detach(head);
            return NULL;
        }
        nd = (struct fw_node *)calloc(1, sizeof(*nd));
        if (!nd) {
            futex_wait_detach(head);
            return NULL;
        }
        nd->w.t = cur;
        nd->w.tag = nd;
        nd->obj = o;
        nd->w.next = o->head;
        o->head = &nd->w;
        nd->next = head;
        head = nd;
    }
    return head;
}

bool futex_wait_woken(void *handle)
{
    struct fw_node *nd = (struct fw_node *)handle;
    for (; nd; nd = nd->next) {
        if (nd->woken)
            return true;
    }
    return false;
}

void futex_wait_detach(void *handle)
{
    struct fw_node *nd = (struct fw_node *)handle;
    while (nd) {
        struct fw_node *nx = nd->next;
        if (!nd->woken)
            fw_unlink_node(nd);
        free(nd);
        nd = nx;
    }
}

void futex_wake_addr(struct process *p, uint64_t uaddr, int n)
{
    uint64_t phys;
    struct futex_obj *o;
    if (!p)
        return;
    phys = process_translate(p, uaddr);
    if (!phys)
        return;
    o = futex_find(phys, false);
    if (o)
        futex_do_wake(o, n);
}

int64_t sys_futex(struct process *p, thread_t *cur, uint64_t uaddr,
                  uint64_t op_raw, uint64_t val, uint64_t val2,
                  uint64_t val3, uint64_t val4)
{
    uint32_t op = (uint32_t)(op_raw & 127);
    uint64_t key = 0;
    uint32_t curval = 0;
    struct futex_obj *o;
    int r;
    switch (op) {
    case 0: /* FUTEX_WAIT */
    case 9: { /* FUTEX_WAIT_BITSET */
        uint64_t dl = UINT64_MAX;
        struct futex_waiter *w;
        if (val2) {
            int64_t ts[2];
            if (sys_copy_from_user(p, ts, (const void *)(uintptr_t)val2,
                                   16) != 0)
                return -EFAULT;
            if (op == 9) /* абсолютный */
                dl = (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
            else /* относительный */
                dl = deadline_after_ms(ts[0] * 1000 + ts[1] / 1000000);
        }
        r = futex_key_and_read(p, uaddr, &key, &curval);
        if (r != 0)
            return r;
        if (curval != (uint32_t)val)
            return -EAGAIN;
        o = futex_find(key, true);
        if (!o)
            return -ENOMEM;
        w = (struct futex_waiter *)calloc(1, sizeof(*w));
        if (!w)
            return -ENOMEM;
        w->t = sched_get_current();
        w->next = o->head;
        o->head = w;
        bool woken = sched_block_current_until(dl);
        /* Снять себя из очереди, если wake ещё не вынул; узел в любом
           случае освобождаем мы (wake только выцепляет). */
        {
            struct futex_waiter **pp = &o->head;
            bool still_linked = false;
            while (*pp) {
                if (*pp == w) {
                    *pp = w->next;
                    still_linked = true;
                    break;
                }
                pp = &(*pp)->next;
            }
            free(w);
            if (!still_linked)
                return 0; /* разбудил futex-WAKE */
            if (signal_interruptible(cur))
                return -EINTR;
            (void)woken;
            return -ETIMEDOUT;
        }
    }
    case 1: /* FUTEX_WAKE */
    case 10: { /* FUTEX_WAKE_BITSET */
        r = futex_key_and_read(p, uaddr, &key, &curval);
        if (r != 0)
            return r;
        o = futex_find(key, false);
        if (!o)
            return 0;
        return futex_do_wake(o, (int)val);
    }
    case 3: /* FUTEX_REQUEUE */
    case 4: { /* FUTEX_CMP_REQUEUE: val3=uaddr2, val4=expected */
        uint64_t key2 = 0;
        uint32_t v2 = 0;
        struct futex_obj *o2;
        int moved = 0;
        int nwake = (int)val;
        int nrequeue = (int)val2;
        r = futex_key_and_read(p, uaddr, &key, &curval);
        if (r != 0)
            return r;
        if (op == 4 && curval != (uint32_t)val4)
            return -EAGAIN;
        r = futex_key_and_read(p, val3, &key2, &v2);
        if (r != 0)
            return r;
        o = futex_find(key, false);
        o2 = futex_find(key2, true);
        if (!o2)
            return -ENOMEM;
        if (!o)
            return 0;
        nwake = futex_do_wake(o, nwake);
        while (o->head && moved < nrequeue) {
            struct futex_waiter *w = o->head;
            o->head = w->next;
            w->next = o2->head;
            o2->head = w;
            moved++;
        }
        return nwake + moved;
    }
    default:
        return -ENOSYS;
    }
}

/* ------------------------------------------------------------------ */
/* clone / clone3                                                      */
/* ------------------------------------------------------------------ */

#define CLONE_FILES_L     0x00000400u
#define CLONE_VM_L        0x00000100u
#define CLONE_SIGHAND_L   0x00000800u
#define CLONE_THREAD_L    0x00010000u
#define CLONE_SETTLS_L    0x00080000u
#define CLONE_PARENT_SETTID_L 0x00100000u
#define CLONE_CHILD_CLEARTID_L 0x00200000u
#define CLONE_CHILD_SETTID_L 0x01000000u
#define CLONE_NS_MASK     0x7E020000u

static void fill_frame_from_regs(struct syscall_regs *regs,
                                 struct interrupt_frame *f, uint64_t rsp)
{
    f->r15 = regs->r15;
    f->r14 = regs->r14;
    f->r13 = regs->r13;
    f->r12 = regs->r12;
    f->r11 = regs->r11;
    f->r10 = regs->r10;
    f->r9 = regs->r9;
    f->r8 = regs->r8;
    f->rbp = regs->rbp;
    f->rdi = regs->rdi;
    f->rsi = regs->rsi;
    f->rdx = regs->rdx;
    f->rcx = regs->rcx;
    f->rbx = regs->rbx;
    f->rax = 0;
    f->rip = regs->user_rip;
    f->cs = 0x1B;
    f->rflags = regs->r11 ? regs->r11 : 0x202;
    f->rsp = rsp;
    f->ss = 0x23;
}

static int64_t clone_common(struct process *p, struct syscall_regs *regs,
                            uint32_t flags, uint64_t stack,
                            uint64_t ptid, uint64_t tls, uint64_t ctid)
{
    thread_t *cur = sched_get_current();
    if (flags & CLONE_NS_MASK)
        return -EINVAL;
    if ((flags & CLONE_THREAD_L) && !(flags & CLONE_VM_L))
        return -EINVAL;
    if (flags & CLONE_VM_L) {
        uint64_t rsp = stack ? stack : regs->user_rsp;
        uint64_t fs = (flags & CLONE_SETTLS_L) ? tls
                                               : (cur ? cur->fs_base : 0);
        /* проверить адреса tid-записей до запуска */
        if ((flags & CLONE_CHILD_SETTID_L) && ctid &&
            !process_kva(p, ctid))
            return -EFAULT;
        if ((flags & CLONE_PARENT_SETTID_L) && ptid &&
            !process_translate(p, ptid))
            return -EFAULT;
        uint64_t tid = sched_spawn_user(p, regs->user_rip, rsp, fs);
        if (!tid)
            return -ENOMEM;
        thread_t *ct = sched_get_by_tid(tid);
        if (ct && cur)
            ct->gs_base = cur->gs_base; /* поток наследует GS */
        if (ct && ct->frame)
            fill_frame_from_regs(regs, ct->frame, rsp);
        if ((flags & CLONE_CHILD_SETTID_L) && ctid) {
            void *kva = process_kva(p, ctid);
            if (kva)
                *(volatile int *)kva = (int)tid;
        }
        if (ct && (flags & CLONE_CHILD_CLEARTID_L))
            ct->clear_tid_addr = ctid;
        if ((flags & CLONE_PARENT_SETTID_L) && ptid) {
            int v = (int)tid;
            sys_copy_to_user(p, (void *)(uintptr_t)ptid, &v, 4);
        }
        return (int64_t)tid;
    }
    /* fork-семантика */
    {
        struct interrupt_frame frame;
        uint64_t rsp = stack ? stack : regs->user_rsp;
        uint64_t cpid = 0;
        memset(&frame, 0, sizeof(frame));
        fill_frame_from_regs(regs, &frame, rsp);
        int r = process_fork(p, &frame, &cpid);
        if (r != 0)
            return r;
        thread_t *ct = sched_get_by_tid(cpid);
        if (ct) {
            if (flags & CLONE_SETTLS_L)
                ct->fs_base = tls;
            if (flags & CLONE_CHILD_CLEARTID_L)
                ct->clear_tid_addr = ctid;
            if ((flags & CLONE_CHILD_SETTID_L) && ctid) {
                struct process *child = process_by_pid(cpid);
                void *kva = child ? process_kva(child, ctid) : NULL;
                if (kva)
                    *(volatile int *)kva = (int)cpid;
            }
        }
        if ((flags & CLONE_PARENT_SETTID_L) && ptid) {
            int v = (int)cpid;
            sys_copy_to_user(p, (void *)(uintptr_t)ptid, &v, 4);
        }
        return (int64_t)cpid;
    }
}

int64_t sys_clone(struct process *p, thread_t *cur,
                  struct syscall_regs *regs, uint64_t flags, uint64_t stack,
                  uint64_t ptid, uint64_t tls, uint64_t ctid)
{
    (void)cur;
    return clone_common(p, regs, (uint32_t)flags, stack, ptid, tls, ctid);
}

struct clone_args_kernel {
    uint64_t flags;
    uint64_t pidfd;
    uint64_t child_tid;
    uint64_t parent_tid;
    uint64_t exit_signal;
    uint64_t stack;
    uint64_t stack_size;
    uint64_t tls;
    uint64_t set_tid;
    uint64_t set_tid_size;
    uint64_t cgroup;
};

int64_t sys_clone3(struct process *p, thread_t *cur,
                   struct syscall_regs *regs, uint64_t args_addr,
                   uint64_t size)
{
    struct clone_args_kernel a;
    uint64_t rsp;
    (void)cur;
    if (size < 64)
        return -EINVAL;
    memset(&a, 0, sizeof(a));
    uint64_t take = size > sizeof(a) ? sizeof(a) : size;
    if (sys_copy_from_user(p, &a, (const void *)(uintptr_t)args_addr,
                           (size_t)take) != 0)
        return -EFAULT;
    rsp = a.stack;
    if (a.stack && a.stack_size)
        rsp = (a.stack + a.stack_size) & ~15ull;
    return clone_common(p, regs, (uint32_t)a.flags, rsp, a.parent_tid,
                        a.tls, a.child_tid);
}

/* ------------------------------------------------------------------ */
/* memfd / shm                                                         */
/* ------------------------------------------------------------------ */

#define MFD_CLOEXEC_L 0x01u
#define MFD_ALLOW_SEALING_L 0x02u
#define MFD_HUGETLB_L 0x04u

static int install_memfd(struct process *p, struct memfd_obj *o,
                         bool cloexec)
{
    struct open_file_desc *ofd = new_ofd(OFD_KIND_MEMFD);
    if (!ofd) {
        memfd_unref(o);
        return -ENOMEM;
    }
    ofd->obj = o;
    ofd->flags = 02 /* O_RDWR */ | (cloexec ? OFD_CLOEXEC : 0);
    int fd = process_fd_install(p, ofd);
    if (fd < 0) {
        process_ofd_release(ofd);
        return fd;
    }
    return fd;
}

int64_t sys_memfd_create(struct process *p, uint64_t name_addr,
                         uint64_t flags)
{
    char name[64];
    struct memfd_obj *o;
    name[0] = 0;
    if (name_addr) {
        int r = sys_strncpy_from_user(p, name,
                                      (const char *)(uintptr_t)name_addr,
                                      sizeof(name));
        if (r < 0)
            return r;
    }
    if (flags & MFD_HUGETLB_L)
        return -EINVAL;
    o = memfd_create_obj(name);
    if (!o)
        return -ENOMEM;
    return install_memfd(p, o, (flags & MFD_CLOEXEC_L) != 0);
}

int shm_sys_open(struct process *p, const char *name, uint64_t flags,
                 uint64_t mode)
{
    struct memfd_obj *o;
    char nm[64];
    size_t n = strlen(name);
    bool create = (flags & 0100) != 0; /* O_CREAT */
    bool excl = (flags & 0200) != 0;   /* O_EXCL */
    (void)mode;
    if (n == 0 || n >= sizeof(nm))
        return -ENOENT;
    for (size_t i = 0; i < n; i++)
        if (name[i] == '/')
            return -ENOENT;
    memcpy(nm, name, n + 1);
    if (create && excl) {
        struct memfd_obj *existing = shm_registry_get(nm, false);
        if (existing) {
            memfd_unref(existing);
            return -EEXIST;
        }
    }
    o = shm_registry_get(nm, create);
    if (!o)
        return -ENOENT;
    if ((flags & 01000) && !(flags & 03)) { /* O_TRUNC на записи */
        memfd_truncate_obj(o, 0);
    }
    return install_memfd(p, o, (flags & O_CLOEXEC) != 0);
}

int procfd_sys_open(struct process *p, int fd)
{
    return process_fd_dup(p, fd);
}

/* ------------------------------------------------------------------ */
/* mmap бэкендов                                                       */
/* ------------------------------------------------------------------ */

int64_t map_place(struct process *p, uint64_t addr, uint64_t need,
                         uint64_t flags, uint64_t *va_out)
{
    if (flags & MAP_FIXED) {
        uint64_t va = align_down_u(addr);
        if (va) {
            /* снять старое, но не ниже нуля */
            process_unmap(p, va, need);
        }
        *va_out = va;
        return 0;
    }
    if (addr) {
        uint64_t va = align_down_u(addr);
        bool free_range = true;
        for (uint64_t i = 0; i < need; i += PAGE_SIZE) {
            if (process_translate(p, va + i)) {
                free_range = false;
                break;
            }
        }
        if (free_range && va >= PAGE_SIZE) {
            *va_out = va;
            return 0;
        }
    }
    if (p->mmap_next < need + PAGE_SIZE)
        return -ENOMEM;
    p->mmap_next -= need;
    *va_out = p->mmap_next;
    return 0;
}

int64_t sys_mmap_memfd(struct process *p, struct open_file_desc *ofd,
                       uint64_t addr, uint64_t len, uint64_t prot,
                       uint64_t flags, uint64_t offset)
{
    struct memfd_obj *o = (struct memfd_obj *)ofd->obj;
    uint64_t need, va;
    uint32_t pte;
    int64_t r;
    if (!o)
        return -ENODEV;
    if (offset & (PAGE_SIZE - 1))
        return -EINVAL;
    if ((prot & PROT_WRITE) && (o->seals & 0x8))
        return -EACCES; /* F_SEAL_WRITE */
    need = align_up_u(len);
    uint64_t last_page = (offset + len) / PAGE_SIZE;
    if (len % PAGE_SIZE)
        last_page++;
    if (last_page) {
        r = memfd_ensure_obj(o, last_page - 1);
        if (r != 0)
            return r;
    }
    r = map_place(p, addr, need, flags, &va);
    if (r != 0)
        return r;
    pte = process_prot_to_pte((uint32_t)prot);
    for (uint64_t i = 0; i < need; i += PAGE_SIZE) {
        uint64_t idx = offset / PAGE_SIZE + i / PAGE_SIZE;
        uint64_t phys = idx < o->npages ? o->pages[idx] : 0;
        if (!phys)
            return -ENOMEM;
        if (vmm_map_page(p->pml4, phys, va + i, pte) != 0)
            return -ENOMEM;
    }
    if (process_add_region_ex(p, va, va + need, (uint32_t)prot,
                              (uint32_t)flags | REGION_SHARED_PAGES, o,
                              offset) != 0)
        return -ENOMEM;
    return (int64_t)va;
}

int64_t sys_mmap_file(struct process *p, struct open_file_desc *ofd,
                      uint64_t addr, uint64_t len, uint64_t prot,
                      uint64_t flags, uint64_t offset)
{
    struct vfs_stat st;
    uint64_t need, va;
    uint32_t pte;
    int64_t r;
    struct file_map_obj *fo;
    if (vfs_fstat(ofd->vfd, &st) != 0)
        return -EINVAL;
    if (!S_ISREG(st.mode))
        return -ENODEV;
    if (offset & (PAGE_SIZE - 1))
        return -EINVAL;
    need = align_up_u(len);
    r = map_place(p, addr, need, flags, &va);
    if (r != 0)
        return r;
    pte = process_prot_to_pte((uint32_t)prot);
    int64_t saved = vfs_lseek(ofd->vfd, 0, SEEK_CUR);
    for (uint64_t i = 0; i < need; i += PAGE_SIZE) {
        void *mem = pmm_alloc(1);
        uint64_t phys;
        uint8_t *kva;
        uint64_t fpos = offset + i;
        if (!mem) {
            if (saved >= 0)
                vfs_lseek(ofd->vfd, saved, SEEK_SET);
            return -ENOMEM;
        }
        phys = (uint64_t)(uintptr_t)mem;
        kva = (uint8_t *)(uintptr_t)(phys + pmm_get_hhdmoffset());
        memset(kva, 0, PAGE_SIZE);
        if (fpos < st.size) {
            uint64_t want = PAGE_SIZE;
            if (fpos + want > st.size)
                want = st.size - fpos;
            vfs_lseek(ofd->vfd, (int64_t)fpos, SEEK_SET);
            ssize_t got = vfs_read(ofd->vfd, kva, (size_t)want);
            (void)got;
        }
        if (vmm_map_page(p->pml4, phys, va + i, pte) != 0) {
            pmm_free(mem, 1);
            if (saved >= 0)
                vfs_lseek(ofd->vfd, saved, SEEK_SET);
            return -ENOMEM;
        }
    }
    if (saved >= 0)
        vfs_lseek(ofd->vfd, saved, SEEK_SET);
    fo = (struct file_map_obj *)calloc(1, sizeof(*fo));
    if (!fo)
        return -ENOMEM;
    fo->ofd = ofd;
    fo->orig_size = st.size > offset ? st.size - offset : 0;
    if (process_add_region_ex(p, va, va + need, (uint32_t)prot,
                              (uint32_t)flags, fo, offset) != 0) {
        free(fo);
        return -ENOMEM;
    }
    return (int64_t)va;
}

/* ------------------------------------------------------------------ */
/* openat, readv/writev/pread/pwrite, getrandom                        */
/* ------------------------------------------------------------------ */

static bool dentry_path(struct vfs_dentry *d, char *out, size_t cap)
{
    const char *segs[32];
    int n = 0;
    size_t len = 0;
    if (!d)
        return false;
    for (struct vfs_dentry *c = d; c && c->d_parent && n < 32; c = c->d_parent)
        segs[n++] = c->d_name ? c->d_name : "";
    /* сеги собраны от листа к корню - пишем в обратном порядке */
    if (n == 0) {
        if (cap < 2)
            return false;
        out[0] = '/';
        out[1] = 0;
        return true;
    }
    for (int i = n - 1; i >= 0; i--) {
        size_t sl = strlen(segs[i]);
        if (len + 1 + sl + 1 > cap)
            return false;
        out[len++] = '/';
        memcpy(out + len, segs[i], sl);
        len += sl;
    }
    out[len] = 0;
    return len > 0;
}

int64_t sys_openat(struct process *p, uint64_t dirfd, uint64_t path_addr,
                   uint64_t flags, uint64_t mode)
{
    char upath[256];
    int r = sys_strncpy_from_user(p, upath,
                                  (const char *)(uintptr_t)path_addr,
                                  sizeof(upath));
    if (r < 0)
        return r;
    if (upath[0] == '/' || (int32_t)dirfd == AT_FDCWD_LINUX) {
        char apath[512];
        r = sys_make_absolute(p, upath, apath, sizeof(apath));
        if (r < 0)
            return r;
        return sys_open_abs(p, apath, flags, mode);
    }
    {
        struct open_file_desc *dofd = process_fd_get(p, (int32_t)dirfd);
        char base[400];
        char joined[512];
        if (!dofd)
            return -EBADF;
        if (dofd->kind != OFD_KIND_VFS || !dofd->file ||
            !dofd->file->f_dentry)
            return -ENOTDIR;
        if (!dentry_path(dofd->file->f_dentry, base, sizeof(base)))
            return -ENOTDIR;
        /* base + "/" + upath, без нормализации .. (как sys_open) */
        size_t bl = strlen(base);
        size_t ul = strlen(upath);
        if (bl + 1 + ul + 1 > sizeof(joined))
            return -ENAMETOOLONG;
        memcpy(joined, base, bl);
        joined[bl] = '/';
        memcpy(joined + bl + 1, upath, ul + 1);
        return sys_open_abs(p, joined, flags, mode);
    }
}

/* Чтение/запись одного куска по позиции (-1 = текущая позиция OFD). */
static int64_t rw_at(struct process *p, struct open_file_desc *ofd,
                     void *buf, uint64_t count, bool is_write, int64_t pos)
{
    (void)p;
    if (ofd->kind == OFD_KIND_VFS) {
        if (pos < 0) {
            return is_write ? (int64_t)vfs_write(ofd->vfd, buf, count)
                            : (int64_t)vfs_read(ofd->vfd, buf, count);
        }
        int64_t saved = vfs_lseek(ofd->vfd, 0, SEEK_CUR);
        int64_t n;
        vfs_lseek(ofd->vfd, pos, SEEK_SET);
        n = is_write ? (int64_t)vfs_write(ofd->vfd, buf, count)
                     : (int64_t)vfs_read(ofd->vfd, buf, count);
        if (saved >= 0)
            vfs_lseek(ofd->vfd, saved, SEEK_SET);
        return n;
    }
    if (ofd->kind == OFD_KIND_MEMFD) {
        struct memfd_obj *o = (struct memfd_obj *)ofd->obj;
        uint64_t at = pos >= 0 ? (uint64_t)pos : ofd->pos;
        int64_t n = is_write ? memfd_pwrite_obj(o, buf, count, at)
                             : memfd_pread_obj(o, buf, count, at);
        if (n > 0 && pos < 0)
            ofd->pos += (uint64_t)n;
        return n;
    }
    if (pos >= 0)
        return -ESPIPE;
    if (ofd->kind == OFD_KIND_SOCKET)
        return is_write ? sock_write_ofd(ofd, buf, count)
                        : sock_read_ofd(ofd, buf, count);
    if (ofd->kind == OFD_KIND_PIPE) {
        bool nb = (ofd->flags & O_NONBLOCK) != 0;
        return is_write ? pipe_write_ofd(ofd, buf, count, nb)
                        : pipe_read_ofd(ofd, buf, count, nb);
    }
    return -EINVAL;
}

/* peek для tee(2): чтение из начала кольца без потребления. */
int64_t pipe_peek_ofd(struct open_file_desc *ofd, void *buf, uint64_t count)
{
    struct pipe_end *e = (struct pipe_end *)ofd->obj;
    struct pipe_obj *o;
    if (!e || e->write_end)
        return -EINVAL;
    o = e->o;
    if (!o)
        return -EINVAL;
    for (;;) {
        uint64_t n = count, done = 0;
        if (o->count == 0) {
            if (o->writers == 0)
                return 0;
            if (ofd->flags & 04000 /* O_NONBLOCK */)
                return -EAGAIN;
            if (signal_interruptible(sched_get_current()))
                return -EINTR;
            sched_sleep_ms(5);
            continue;
        }
        if (n > o->count)
            n = o->count;
        while (done < n) {
            uint64_t idx = (o->head + done) % o->cap;
            uint64_t chunk = o->cap - idx;
            if (chunk > n - done)
                chunk = n - done;
            memcpy((uint8_t *)buf + done, o->buf + idx, (size_t)chunk);
            done += chunk;
        }
        return (int64_t)done;
    }
}

int64_t sys_readv(struct process *p, uint64_t fd, uint64_t iov_addr,
                  uint64_t cnt, uint64_t is_write_arg, int64_t pos)
{
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    bool is_write = is_write_arg != 0;
    uint64_t total = 0;
    if (!ofd)
        return -EBADF;
    if (cnt > 1024)
        return -EINVAL;
    for (uint64_t i = 0; i < cnt; i++) {
        struct linux_iovec iov;
        int64_t at = pos >= 0 ? pos + (int64_t)total : -1;
        if (sys_copy_from_user(p, &iov,
                               (const void *)(uintptr_t)(iov_addr +
                                                         i * sizeof(iov)),
                               sizeof(iov)) != 0)
            return total ? (int64_t)total : -EFAULT;
        if (!iov.iov_len)
            continue;
        if (!sys_user_range_ok(p, iov.iov_base, iov.iov_len))
            return total ? (int64_t)total : -EFAULT;
        int64_t n = rw_at(p, ofd, (void *)(uintptr_t)iov.iov_base,
                          iov.iov_len, is_write, at);
        if (n < 0)
            return total ? (int64_t)total : n;
        total += (uint64_t)n;
        if ((uint64_t)n < iov.iov_len) {
            if (is_write && (uint64_t)n == 0)
                break;
            if (!is_write)
                break;
        }
    }
    return (int64_t)total;
}

int64_t sys_getrandom(struct process *p, uint64_t buf, uint64_t len,
                      uint64_t flags)
{
    static uint64_t state;
    uint8_t tmp[64];
    uint64_t done = 0;
    (void)flags;
    if (len && !sys_user_range_ok(p, buf, len))
        return -EFAULT;
    if (!state)
        state = sched_get_time_ns() ^ 0x9E3779B97F4A7C15ull ^
                (uint64_t)(uintptr_t)buf;
    while (done < len) {
        uint64_t chunk = len - done;
        if (chunk > sizeof(tmp))
            chunk = sizeof(tmp);
        for (uint64_t i = 0; i < chunk; i += 8) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            uint64_t v = state + sched_get_time_ns();
            uint64_t room = chunk - i;
            memcpy(tmp + i, &v, room < 8 ? (size_t)room : 8);
        }
        if (sys_copy_to_user(p, (void *)(uintptr_t)(buf + done), tmp,
                             (size_t)chunk) != 0)
            return done ? (int64_t)done : -EFAULT;
        done += chunk;
    }
    return (int64_t)done;
}

/* sendmmsg/recvmmsg: массив struct mmsghdr (msghdr + u32 msg_len, 64 байта). */
struct linux_mmsghdr {
    struct linux_msghdr msg_hdr;
    uint32_t msg_len;
    uint32_t pad;
};
_Static_assert(sizeof(struct linux_mmsghdr) == 64, "mmsghdr: 64 байта");

#define LMMSG_MAX_VLEN  1024u    /* UIO_MAXIOV */
#define LMSG_WAITFORONE 0x10000

int64_t sys_sendmmsg(struct process *p, uint64_t fd, uint64_t vec,
                     uint64_t vlen, uint64_t flags)
{
    if (vlen > LMMSG_MAX_VLEN)
        vlen = LMMSG_MAX_VLEN;
    uint32_t done = 0;
    for (uint64_t i = 0; i < vlen; i++) {
        uint64_t addr = vec + i * sizeof(struct linux_mmsghdr);
        int64_t n = sys_sendmsg(p, fd, addr, flags);
        if (n < 0)
            return done ? (int64_t)done : n;
        uint32_t len = (uint32_t)n;
        if (sys_copy_to_user(p, (void *)(uintptr_t)(addr + offsetof(struct linux_mmsghdr, msg_len)),
                             &len, sizeof(len)) != 0)
            return done ? (int64_t)done : -EFAULT;
        done++;
    }
    return (int64_t)done;
}

/* recvmmsg: таймаут. Для сокетов lwip ставится SO_RCVTIMEO на сам сокет
 * (блокировка с таймаутом в стеке); для остальных fd - опрос без блокировки. */
static int64_t recvmmsg_loop(struct process *p, uint64_t fd, uint64_t vec,
                             uint64_t vlen, uint64_t flags, bool has_timeout,
                             uint64_t deadline, bool use_so, int lwip_fd,
                             uint32_t *out_done)
{
    uint32_t done = 0;
    for (uint64_t i = 0; i < vlen; i++) {
        uint64_t addr = vec + i * sizeof(struct linux_mmsghdr);
        uint64_t f = flags;
        /* MSG_WAITFORONE: первое сообщение ждём, остальные без ожидания. */
        if (done > 0 && (flags & LMSG_WAITFORONE))
            f |= LMSG_DONTWAIT;
        int64_t n;
        if (has_timeout && use_so) {
            uint64_t now = time_get_uptime_ns();
            if (now >= deadline && done > 0)
                break;
            uint64_t rem = now >= deadline ? 0 : deadline - now;
            struct timeval tv;
            tv.tv_sec = (long)(rem / 1000000000ULL);
            tv.tv_usec = (long)((rem % 1000000000ULL) / 1000ULL);
            if (tv.tv_sec == 0 && tv.tv_usec == 0)
                tv.tv_usec = 1; /* 0 у lwip означает «без таймаута» */
            lwip_setsockopt(lwip_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            n = sys_recvmsg(p, fd, addr, f);
        } else {
            for (;;) {
                n = sys_recvmsg(p, fd, addr, has_timeout ? (f | LMSG_DONTWAIT) : f);
                if (n != -EAGAIN || !has_timeout || (f & LMSG_DONTWAIT))
                    break;
                if (time_get_uptime_ns() >= deadline)
                    break;
                sched_yield();
            }
        }
        if (n < 0) {
            *out_done = done;
            return done ? (int64_t)done : n;
        }
        uint32_t len = (uint32_t)n;
        if (sys_copy_to_user(p, (void *)(uintptr_t)(addr + offsetof(struct linux_mmsghdr, msg_len)),
                             &len, sizeof(len)) != 0) {
            *out_done = done;
            return done ? (int64_t)done : -EFAULT;
        }
        done++;
        if (has_timeout && time_get_uptime_ns() >= deadline)
            break;
    }
    *out_done = done;
    return (int64_t)done;
}

int64_t sys_recvmmsg(struct process *p, uint64_t fd, uint64_t vec,
                     uint64_t vlen, uint64_t flags, uint64_t timeout)
{
    if (vlen > LMMSG_MAX_VLEN)
        vlen = LMMSG_MAX_VLEN;
    bool has_timeout = false;
    uint64_t deadline = 0;
    if (timeout) {
        int64_t ts[2]; /* struct timespec: sec, nsec */
        if (sys_copy_from_user(p, ts, (const void *)(uintptr_t)timeout,
                               sizeof(ts)) != 0)
            return -EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL)
            return -EINVAL;
        deadline = time_get_uptime_ns() + (uint64_t)ts[0] * 1000000000ULL +
                   (uint64_t)ts[1];
        has_timeout = true;
    }
    struct open_file_desc *sfd = process_fd_get(p, (int)fd);
    bool use_so = has_timeout && sfd && sfd->kind == OFD_KIND_SOCKET &&
                  sfd->lwip_sock >= 0;
    int lwip_fd = use_so ? sfd->lwip_sock : -1;
    /* Сохраняем прежний SO_RCVTIMEO сокета и восстанавливаем после. */
    struct timeval old_tv;
    socklen_t old_len = sizeof(old_tv);
    bool have_old = false;
    if (use_so && lwip_getsockopt(lwip_fd, SOL_SOCKET, SO_RCVTIMEO, &old_tv,
                                  &old_len) == 0)
        have_old = true;
    uint32_t done = 0;
    int64_t r = recvmmsg_loop(p, fd, vec, vlen, flags, has_timeout, deadline,
                              use_so, lwip_fd, &done);
    if (use_so && have_old)
        lwip_setsockopt(lwip_fd, SOL_SOCKET, SO_RCVTIMEO, &old_tv, old_len);
    else if (use_so) {
        struct timeval zero = {0, 0};
        lwip_setsockopt(lwip_fd, SOL_SOCKET, SO_RCVTIMEO, &zero, sizeof(zero));
    }
    return r;
}
