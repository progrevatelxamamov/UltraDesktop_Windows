#include <syscall/syscall.h>
#include <elf/elf.h>
#include <drm/drm.h>
#include <fs/vfs.h>
#include <mm/malloc.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <memory.h>
#include <string.h>
#include <errno.h>
#include <klog.h>
#include <cpu/msr.h>
#include <services/globaltimeservice.h>
#include <uacpi/uacpi.h>
#include <uacpi/sleep.h>

extern void syscall_entry_asm(void);

/* struct rusage: ru_utime/ru_stime (timeval) и 14 нулевых полей. */
static int fill_rusage(struct process *p, uint64_t addr, uint64_t cpu_ns)
{
    if (!addr)
        return 0;
    int64_t ru[18];
    memset(ru, 0, sizeof(ru));
    ru[0] = (int64_t)(cpu_ns / 1000000000ULL);
    ru[1] = (int64_t)((cpu_ns % 1000000000ULL) / 1000ULL);
    return sys_copy_to_user(p, (void *)(uintptr_t)addr, ru, sizeof(ru)) ? -EFAULT : 0;
}

/* prlimit64/getrlimit/setrlimit: old_addr/new_addr - struct rlimit {cur,max}. */
static int64_t rlimit_op(struct process *p, uint64_t pid, uint64_t res,
                         uint64_t new_addr, uint64_t old_addr)
{
    if (pid != 0 && (int)pid != (int)p->pid)
        return -ESRCH; /* чужие процессы не трогаем */
    if (res >= 16)
        return -EINVAL;
    uint64_t old[2] = {p->rlim_cur[res], p->rlim_max[res]};
    if (old_addr) {
        if (sys_copy_to_user(p, (void *)(uintptr_t)old_addr, old, sizeof(old)) != 0)
            return -EFAULT;
    }
    if (new_addr) {
        uint64_t nw[2];
        if (sys_copy_from_user(p, nw, (const void *)(uintptr_t)new_addr, sizeof(nw)) != 0)
            return -EFAULT;
        if (nw[0] > nw[1])
            return -EINVAL; /* soft > hard */
        if (nw[1] > p->rlim_max[res] && p->rlim_max[res] != ~0ULL)
            return -EPERM; /* поднимать hard нельзя */
        p->rlim_cur[res] = nw[0];
        p->rlim_max[res] = nw[1];
    }
    return 0;
}

static void yield_cpu(void)
{
    __asm__ volatile("sti");
    __asm__ volatile("hlt");
    __asm__ volatile("cli");
}

void syscall_init(void)
{
    uint64_t star = (0x08ULL << 32) | (0x08ULL << 48);
    wrmsr(MSR_STAR, star);
    wrmsr(MSR_LSTAR, (uint64_t)(uintptr_t)syscall_entry_asm);
    wrmsr(MSR_FMASK, (1ULL << 9) | (1ULL << 10) | (1ULL << 18));
    uint64_t efer = rdmsr(MSR_EFER);
    wrmsr(MSR_EFER, efer | EFER_SCE | (1ULL << 11));
    klog_loginfo("[syscall] handler installed at %p\n\r",
                 (void *)syscall_entry_asm);
}

bool sys_user_range_ok(struct process *p, uint64_t addr, uint64_t size)
{
    if (!p)
        return false;
    if (addr > USER_VA_LIMIT)
        return false;
    if (size > USER_VA_LIMIT - addr)
        return false;
    uint64_t va = addr;
    uint64_t end = addr + size;
    while (va < end) {
        if (!process_translate(p, va))
            return false;
        va = (va & ~(PAGE_SIZE - 1)) + PAGE_SIZE;
    }
    if (size == 0)
        return true;
    return process_translate(p, addr) != 0;
}

int sys_copy_from_user(struct process *p, void *dst, const void *src,
                          size_t n)
{
    if (!sys_user_range_ok(p, (uint64_t)(uintptr_t)src, n))
        return -EFAULT;
    memcpy(dst, src, n);
    return 0;
}

int sys_copy_to_user(struct process *p, void *dst, const void *src,
                        size_t n)
{
    if (!sys_user_range_ok(p, (uint64_t)(uintptr_t)dst, n))
        return -EFAULT;
    memcpy(dst, src, n);
    return 0;
}

int sys_strncpy_from_user(struct process *p, char *dst, const char *src,
                             size_t max)
{
    if (max == 0)
        return -EINVAL;
    dst[0] = 0;
    for (size_t i = 0; i + 1 < max; i++) {
        uint64_t a = (uint64_t)(uintptr_t)src + i;
        if (a > USER_VA_LIMIT)
            return -EFAULT;
        if ((a & (PAGE_SIZE - 1)) == 0 && i > 0) {
            if (!process_translate(p, a))
                return -EFAULT;
        }
        char c = src[i];
        dst[i] = c;
        dst[i + 1] = 0;
        if (c == 0)
            return (int)i;
    }
    return -ENAMETOOLONG;
}

int sys_make_absolute(struct process *p, const char *path, char *out,
                         size_t cap)
{
    char tmp[512];
    if (!path || !path[0])
        return -ENOENT;
    if (path[0] == '/') {
        size_t n = strlen(path);
        if (n >= sizeof(tmp))
            return -ENAMETOOLONG;
        memcpy(tmp, path, n + 1);
    } else {
        const char *cwd = (p && p->cwd[0]) ? p->cwd : "/";
        size_t clen = strlen(cwd);
        size_t plen = strlen(path);
        size_t o = clen;
        if (clen + 1 + plen >= sizeof(tmp))
            return -ENAMETOOLONG;
        memcpy(tmp, cwd, clen);
        if (o == 0 || tmp[o - 1] != '/')
            tmp[o++] = '/';
        memcpy(tmp + o, path, plen);
        tmp[o + plen] = 0;
    }
    /* chroot(2): все абсолютные пути получают префикс корня процесса. */
    if (p && p->chroot_path[0]) {
        size_t clen = strlen(p->chroot_path);
        if (strncmp(tmp, p->chroot_path, clen) != 0) {
            size_t tlen = strlen(tmp);
            if (clen + tlen >= cap)
                return -ENAMETOOLONG;
            memcpy(out, p->chroot_path, clen);
            memcpy(out + clen, tmp, tlen + 1);
            return 0;
        }
    }
    {
        size_t n = strlen(tmp);
        if (n >= cap)
            return -ENAMETOOLONG;
        memcpy(out, tmp, n + 1);
        return 0;
    }
}

static int sys_read(struct process *p, struct open_file_desc *ofd,
                    uint64_t buf_addr, uint64_t count)
{
    if (!sys_user_range_ok(p, buf_addr, count))
        return -EFAULT;
    void *buf = (void *)(uintptr_t)buf_addr;
    if (ofd->kind == OFD_KIND_VFS)
        return (int)vfs_read(ofd->vfd, buf, count);
    if (ofd->kind == OFD_KIND_FB) {
        struct drm_device *dev = drm_get_device(ofd->drm_index);
        struct drm_fb *fb = dev ? drm_primary_fb(dev) : NULL;
        if (!fb || !fb->virt)
            return -ENODEV;
        uint64_t avail = ofd->pos < fb->size ? fb->size - ofd->pos : 0;
        uint64_t n = count < avail ? count : avail;
        memcpy(buf, (uint8_t *)fb->virt + ofd->pos, n);
        ofd->pos += n;
        return (int)n;
    }
    if (ofd->kind == OFD_KIND_MEMFD) {
        int64_t n = memfd_pread_obj((struct memfd_obj *)ofd->obj, buf,
                                    count, ofd->pos);
        if (n > 0)
            ofd->pos += (uint64_t)n;
        return (int)n;
    }
    if (ofd->kind == OFD_KIND_SOCKET)
        return (int)sock_read_ofd(ofd, buf, count);
    if (ofd->kind == OFD_KIND_UNXSOCK)
        return (int)unix_read_ofd(ofd, buf, count);
    if (ofd->kind == OFD_KIND_PIPE)
        return (int)pipe_read_ofd(ofd, buf, count,
                                  (ofd->flags & O_NONBLOCK) != 0);
    if (ofd->kind == OFD_KIND_TIMERFD)
        return (int)timerfd_read_ofd(ofd, buf, count);
    if (ofd->kind == OFD_KIND_EVENTFD)
        return (int)eventfd_read_ofd(ofd, buf, count);
    if (ofd->kind == OFD_KIND_SIGNALFD)
        return (int)signalfd_read_ofd(ofd, buf, count);
    if (ofd->kind == OFD_KIND_INOTIFY)
        return (int)inotify_read_ofd(ofd, buf, count);
    return -EINVAL;
}

static int sys_write(struct process *p, struct open_file_desc *ofd,
                     uint64_t buf_addr, uint64_t count)
{
    if (!sys_user_range_ok(p, buf_addr, count))
        return -EFAULT;
    const void *buf = (const void *)(uintptr_t)buf_addr;
    if (ofd->kind == OFD_KIND_VFS)
        return (int)vfs_write(ofd->vfd, buf, count);
    if (ofd->kind == OFD_KIND_FB) {
        struct drm_device *dev = drm_get_device(ofd->drm_index);
        struct drm_fb *fb = dev ? drm_primary_fb(dev) : NULL;
        if (!fb || !fb->virt)
            return -ENODEV;
        uint64_t avail = ofd->pos < fb->size ? fb->size - ofd->pos : 0;
        uint64_t n = count < avail ? count : avail;
        memcpy((uint8_t *)fb->virt + ofd->pos, buf, n);
        ofd->pos += n;
        return (int)n;
    }
    if (ofd->kind == OFD_KIND_MEMFD) {
        int64_t n = memfd_pwrite_obj((struct memfd_obj *)ofd->obj, buf,
                                     count, ofd->pos);
        if (n > 0)
            ofd->pos += (uint64_t)n;
        return (int)n;
    }
    if (ofd->kind == OFD_KIND_SOCKET)
        return (int)sock_write_ofd(ofd, buf, count);
    if (ofd->kind == OFD_KIND_UNXSOCK)
        return (int)unix_write_ofd(ofd, buf, count);
    if (ofd->kind == OFD_KIND_PIPE)
        return (int)pipe_write_ofd(ofd, buf, count,
                                   (ofd->flags & O_NONBLOCK) != 0);
    if (ofd->kind == OFD_KIND_EVENTFD)
        return (int)eventfd_write_ofd(ofd, buf, count);
    return -EINVAL;
}

static int parse_card_index(const char *path, int *idx_out)
{
    const char *pfx = "/dev/dri/card";
    size_t plen = strlen(pfx);
    if (strncmp(path, pfx, plen) != 0)
        return -EINVAL;
    const char *d = path + plen;
    if (*d < '0' || *d > '9')
        return -EINVAL;
    long n = 0;
    while (*d >= '0' && *d <= '9') {
        n = n * 10 + (*d - '0');
        d++;
    }
    if (*d != 0)
        return -EINVAL;
    *idx_out = (int)n;
    return 0;
}

int sys_open_abs(struct process *p, const char *apath, uint64_t flags,
                 uint64_t mode)
{
    if (strncmp(apath, "/dev/shm/", 9) == 0)
        return shm_sys_open(p, apath + 9, flags, mode);
    if (strncmp(apath, "/proc/self/fd/", 14) == 0) {
        const char *d = apath + 14;
        long n = 0;
        bool ok = *d != 0;
        while (*d >= '0' && *d <= '9') {
            n = n * 10 + (*d - '0');
            d++;
        }
        if (!ok || *d != 0)
            return -ENOENT;
        return procfd_sys_open(p, (int)n);
    }
    if (strcmp(apath, "/dev/fb0") == 0) {
        if (drm_device_count() < 1)
            return -ENODEV;
        struct open_file_desc *ofd =
            (struct open_file_desc *)calloc(1, sizeof(*ofd));
        if (!ofd)
            return -ENOMEM;
        ofd->kind = OFD_KIND_FB;
        ofd->drm_index = 0;
        ofd->vfd = -1;
        ofd->flags = (uint32_t)flags |
            ((flags & O_CLOEXEC) ? OFD_CLOEXEC : 0);
        ofd->refcount = 1;
        return process_fd_install(p, ofd);
    }
    int card = -1;
    if (parse_card_index(apath, &card) == 0) {
        if (!drm_get_device(card))
            return -ENODEV;
        struct open_file_desc *ofd =
            (struct open_file_desc *)calloc(1, sizeof(*ofd));
        if (!ofd)
            return -ENOMEM;
        ofd->kind = OFD_KIND_DRM;
        ofd->drm_index = card;
        ofd->vfd = -1;
        ofd->flags = (uint32_t)flags |
            ((flags & O_CLOEXEC) ? OFD_CLOEXEC : 0);
        ofd->refcount = 1;
        return process_fd_install(p, ofd);
    }
    return process_fd_open_vfs(p, apath, (int)flags, (vfs_mode_t)mode);
}

static int sys_open(struct process *p, uint64_t path_addr, uint64_t flags,
                    uint64_t mode)
{
    char upath[256];
    int r = sys_strncpy_from_user(p, upath, (const char *)(uintptr_t)path_addr,
                              sizeof(upath));
    if (r < 0)
        return r;
    char apath[512];
    r = sys_make_absolute(p, upath, apath, sizeof(apath));
    if (r < 0)
        return r;
    return sys_open_abs(p, apath, flags, mode);
}

/* Linux x86-64 struct stat: 144 байта, времена в секундах. */
struct linux_stat {
    uint64_t dev;
    uint64_t ino;
    uint64_t nlink;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t pad0;
    uint64_t rdev;
    uint64_t size;
    uint64_t blksize;
    uint64_t blocks;
    int64_t atime;
    uint64_t atime_nsec;
    int64_t mtime;
    uint64_t mtime_nsec;
    int64_t ctime;
    uint64_t ctime_nsec;
    uint64_t reserved[3];
};

int linux_copy_stat(struct process *p, uint64_t buf_addr,
                    const struct vfs_stat *st)
{
    struct linux_stat ls;
    memset(&ls, 0, sizeof(ls));
    ls.dev = st->dev;
    ls.ino = st->ino;
    ls.nlink = st->nlink ? st->nlink : 1;
    ls.mode = st->mode;
    ls.uid = st->uid;
    ls.gid = st->gid;
    ls.rdev = st->rdev;
    ls.size = st->size;
    ls.blksize = 4096;
    ls.blocks = (st->size + 511) / 512;
    ls.atime = st->atime;
    ls.mtime = st->mtime;
    ls.ctime = st->ctime;
    return sys_copy_to_user(p, (void *)(uintptr_t)buf_addr, &ls, sizeof(ls));
}

static int sys_fstat(struct process *p, struct open_file_desc *ofd,
                     uint64_t buf_addr)
{
    struct vfs_stat st;
    memset(&st, 0, sizeof(st));
    if (ofd->kind == OFD_KIND_VFS) {
        int r = vfs_fstat(ofd->vfd, &st);
        if (r < 0)
            return r;
    } else if (ofd->kind == OFD_KIND_MEMFD) {
        struct memfd_obj *o = (struct memfd_obj *)ofd->obj;
        st.mode = S_IFREG | 0600;
        st.size = o ? o->size : 0;
        st.nlink = 1;
    } else if (ofd->kind == OFD_KIND_SOCKET || ofd->kind == OFD_KIND_UNXSOCK) {
        st.mode = S_IFSOCK | 0777;
        st.nlink = 1;
    } else if (ofd->kind == OFD_KIND_PIPE) {
        st.mode = S_IFIFO | 0600;
        st.nlink = 1;
    } else if (ofd->kind == OFD_KIND_MQ) {
        st.mode = S_IFREG | 0600;
        st.nlink = 1;
    } else if (ofd->kind == OFD_KIND_TIMERFD || ofd->kind == OFD_KIND_EVENTFD ||
               ofd->kind == OFD_KIND_SIGNALFD || ofd->kind == OFD_KIND_INOTIFY ||
               ofd->kind == OFD_KIND_PIDFD || ofd->kind == OFD_KIND_IORING) {
        st.mode = 0020000 | 0600; /* S_IFCHR */
        st.nlink = 1;
    } else {
        struct drm_device *dev = drm_get_device(ofd->drm_index);
        struct drm_fb *fb = dev ? drm_primary_fb(dev) : NULL;
        st.mode = 0020666;
        st.size = fb ? fb->size : 0;
        st.nlink = 1;
    }
    return linux_copy_stat(p, buf_addr, &st);
}

static int sys_lseek(struct process *p, struct open_file_desc *ofd,
                     int64_t offset, uint64_t whence)
{
    if (ofd->kind == OFD_KIND_VFS)
        return (int)vfs_lseek(ofd->vfd, offset, (int)whence);
    if (ofd->kind == OFD_KIND_FB) {
        struct drm_device *dev = drm_get_device(ofd->drm_index);
        struct drm_fb *fb = dev ? drm_primary_fb(dev) : NULL;
        uint64_t size = fb ? fb->size : 0;
        int64_t base = 0;
        if (whence == SEEK_CUR)
            base = (int64_t)ofd->pos;
        else if (whence == SEEK_END)
            base = (int64_t)size;
        int64_t np = base + offset;
        if (np < 0)
            return -EINVAL;
        ofd->pos = (uint64_t)np;
        return (int)np;
    }
    if (ofd->kind == OFD_KIND_MEMFD) {
        struct memfd_obj *o = (struct memfd_obj *)ofd->obj;
        int64_t base = 0;
        int64_t np;
        if (whence == SEEK_CUR)
            base = (int64_t)ofd->pos;
        else if (whence == SEEK_END)
            base = (int64_t)o->size;
        else if (whence != SEEK_SET)
            return -EINVAL;
        np = base + offset;
        if (np < 0)
            return -EINVAL;
        ofd->pos = (uint64_t)np;
        return (int)np;
    }
    if (ofd->kind == OFD_KIND_SOCKET || ofd->kind == OFD_KIND_EPOLL ||
        ofd->kind == OFD_KIND_PIPE || ofd->kind == OFD_KIND_UNXSOCK ||
        ofd->kind == OFD_KIND_TIMERFD || ofd->kind == OFD_KIND_EVENTFD ||
        ofd->kind == OFD_KIND_SIGNALFD || ofd->kind == OFD_KIND_INOTIFY ||
        ofd->kind == OFD_KIND_PIDFD || ofd->kind == OFD_KIND_IORING ||
        ofd->kind == OFD_KIND_MQ)
        return -ESPIPE;
    return -EINVAL;
}

static int sys_mmap_fb(struct process *p, struct open_file_desc *ofd,
                       uint64_t addr, uint64_t len, uint64_t prot,
                       uint64_t flags, uint64_t offset)
{
    struct drm_device *dev = drm_get_device(ofd->drm_index);
    struct drm_fb *fb = dev ? drm_primary_fb(dev) : NULL;
    if (!fb)
        return -ENODEV;
    uint64_t need = (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    uint64_t va;
    if (flags & MAP_FIXED) {
        va = addr & ~(PAGE_SIZE - 1);
        process_unmap(p, va, need);
    } else {
        if (p->mmap_next < need + PAGE_SIZE)
            return -ENOMEM;
        p->mmap_next -= need;
        va = p->mmap_next;
    }
    uint32_t pte = process_prot_to_pte((uint32_t)prot);
    for (uint64_t i = 0; i < need; i += PAGE_SIZE) {
        uint64_t phys = fb->phys + offset + i;
        if (phys >= fb->phys + fb->size && i > 0) {
            phys = fb->phys + (i % (fb->size ? fb->size : PAGE_SIZE));
        }
        if (vmm_map_page(p->pml4, phys, va + i, pte) != 0)
            return -ENOMEM;
    }
    if (process_add_region(p, va, va + need, (uint32_t)prot,
                           MAP_DEVICE | (uint32_t)flags) != 0)
        return -ENOMEM;
    (void)addr;
    return (int64_t)va;
}

static int64_t sys_mmap(struct process *p, uint64_t addr, uint64_t len,
                        uint64_t prot, uint64_t flags, int64_t fd,
                        uint64_t offset)
{
    if (len == 0)
        return -EINVAL;
    if (fd < 0 || (flags & MAP_ANONYMOUS)) {
        uint64_t r = process_anon_map(p, addr, len, (uint32_t)prot,
                                      (uint32_t)flags);
        return r ? (int64_t)r : -ENOMEM;
    }
    struct open_file_desc *ofd = process_fd_get(p, (int)fd);
    if (!ofd)
        return -EBADF;
    if (ofd->kind == OFD_KIND_FB || ofd->kind == OFD_KIND_DRM)
        return sys_mmap_fb(p, ofd, addr, len, prot, flags, offset);
    if (ofd->kind == OFD_KIND_MEMFD)
        return sys_mmap_memfd(p, ofd, addr, len, prot, flags, offset);
    if (ofd->kind == OFD_KIND_IORING)
        return sys_mmap_iouring(p, ofd, addr, len, prot, flags, offset);
    if (ofd->kind == OFD_KIND_VFS)
        return sys_mmap_file(p, ofd, addr, len, prot, flags, offset);
    return -ENODEV;
}

static int sys_ioctl_fb(struct process *p, struct open_file_desc *ofd,
                        uint64_t cmd, uint64_t arg)
{
    if (cmd != FBIOGET_INFO)
        return -ENOTTY;
    struct drm_device *dev = drm_get_device(ofd->drm_index);
    struct drm_fb *fb = dev ? drm_primary_fb(dev) : NULL;
    if (!fb)
        return -ENODEV;
    struct fb_info info;
    memset(&info, 0, sizeof(info));
    info.width = fb->width;
    info.height = fb->height;
    info.pitch = fb->pitch;
    info.bpp = fb->bpp;
    info.phys = fb->phys;
    info.size = fb->size;
    return sys_copy_to_user(p, (void *)(uintptr_t)arg, &info, sizeof(info));
}

static int sys_ioctl(struct process *p, struct open_file_desc *ofd,
                     uint64_t cmd, uint64_t arg)
{
    if (ofd->kind == OFD_KIND_FB)
        return sys_ioctl_fb(p, ofd, cmd, arg);
    if (ofd->kind != OFD_KIND_DRM)
        return -ENOTTY;
    struct drm_device *dev = drm_get_device(ofd->drm_index);
    if (!dev)
        return -ENODEV;
    int r;
    switch (cmd) {
    case DRM_IOCTL_GET_DEVICE_INFO: {
        struct drm_device_info info;
        memset(&info, 0, sizeof(info));
        r = drm_ioctl_kernel(dev, cmd, &info);
        if (r == 0)
            r = sys_copy_to_user(p, (void *)(uintptr_t)arg, &info, sizeof(info));
        return r;
    }
    case DRM_IOCTL_GET_CONNECTOR: {
        struct drm_connector_req req;
        memset(&req, 0, sizeof(req));
        r = sys_copy_from_user(p, &req, (const void *)(uintptr_t)arg, sizeof(req));
        if (r != 0)
            return r;
        r = drm_ioctl_kernel(dev, cmd, &req);
        if (r == 0)
            r = sys_copy_to_user(p, (void *)(uintptr_t)arg, &req, sizeof(req));
        return r;
    }
    case DRM_IOCTL_SET_MODE: {
        struct drm_mode_req req;
        r = sys_copy_from_user(p, &req, (const void *)(uintptr_t)arg, sizeof(req));
        if (r != 0)
            return r;
        return drm_ioctl_kernel(dev, cmd, &req);
    }
    case DRM_IOCTL_CREATE_FB: {
        struct drm_create_fb_req req;
        r = sys_copy_from_user(p, &req, (const void *)(uintptr_t)arg, sizeof(req));
        if (r != 0)
            return r;
        r = drm_ioctl_kernel(dev, cmd, &req);
        if (r == 0)
            r = sys_copy_to_user(p, (void *)(uintptr_t)arg, &req, sizeof(req));
        return r;
    }
    case DRM_IOCTL_DESTROY_FB: {
        struct drm_destroy_fb_req req;
        r = sys_copy_from_user(p, &req, (const void *)(uintptr_t)arg, sizeof(req));
        if (r != 0)
            return r;
        return drm_ioctl_kernel(dev, cmd, &req);
    }
    case DRM_IOCTL_SET_CRTC: {
        struct drm_set_crtc_req req;
        r = sys_copy_from_user(p, &req, (const void *)(uintptr_t)arg, sizeof(req));
        if (r != 0)
            return r;
        return drm_ioctl_kernel(dev, cmd, &req);
    }
    case DRM_IOCTL_GET_FB: {
        struct drm_get_fb_req req;
        memset(&req, 0, sizeof(req));
        r = sys_copy_from_user(p, &req, (const void *)(uintptr_t)arg, sizeof(req));
        if (r != 0)
            return r;
        r = drm_ioctl_kernel(dev, cmd, &req);
        if (r == 0)
            r = sys_copy_to_user(p, (void *)(uintptr_t)arg, &req, sizeof(req));
        return r;
    }
    default:
        return -ENOTTY;
    }
}

static char **copy_user_string_array(struct process *p, uint64_t addr,
                                     int *count_out)
{
    *count_out = 0;
    if (!addr)
        return NULL;
    uint64_t ptrs[64];
    int n = 0;
    while (n < 64) {
        uint64_t one = 0;
        if (sys_copy_from_user(p, &one, (const void *)(uintptr_t)(addr + (uint64_t)n * 8), 8) != 0)
            break;
        ptrs[n] = one;
        if (!one)
            break;
        n++;
    }
    char **arr = (char **)calloc(n + 1, sizeof(char *));
    if (!arr)
        return NULL;
    for (int i = 0; i < n; i++) {
        char *s = (char *)malloc(256);
        if (!s)
            break;
        if (sys_strncpy_from_user(p, s, (const char *)(uintptr_t)ptrs[i],
                              256) < 0) {
            free(s);
            break;
        }
        arr[i] = s;
    }
    arr[n] = NULL;
    *count_out = n;
    return arr;
}

static void free_string_array(char **arr, int n)
{
    if (!arr)
        return;
    for (int i = 0; i < n; i++)
        free(arr[i]);
    free(arr);
}

/* execve с уже разрешённым абсолютным путём (общая часть execve и execveat). */
static int64_t sys_execve_abs(struct process *p, thread_t *cur, const char *apath,
                              uint64_t argv_addr, uint64_t envp_addr,
                              struct syscall_regs *regs)
{
    int r;
    int argc = 0, envc = 0;
    char **kargv = copy_user_string_array(p, argv_addr, &argc);
    char **kenvp = copy_user_string_array(p, envp_addr, &envc);
    if (argv_addr && !kargv) {
        free_string_array(kenvp, envc);
        return -EFAULT;
    }
    if (envp_addr && !kenvp) {
        free_string_array(kargv, argc);
        return -EFAULT;
    }
    uint64_t entry = 0, rsp = 0, fs_base = 0;
    r = elf_load_image(p, apath, kargv, kenvp, &entry, &rsp, &fs_base);
    free_string_array(kargv, argc);
    free_string_array(kenvp, envc);
    if (r != 0)
        return r;
    /* FD_CLOEXEC закрываются при execve. */
    if (p->fds) {
        for (int i = 0; i < PROCESS_MAX_FDS; i++) {
            struct open_file_desc *ofd = p->fds[i];
            if (ofd && p->fd_cloexec[i])
                process_fd_close(p, i);
        }
    }
    cur->fs_base = fs_base;
    wrmsr(MSR_FS_BASE, fs_base);
    /* exec сбрасывает GS в 0 (как в Linux). */
    cur->gs_base = 0;
    wrmsr(MSR_KERNEL_GS_BASE, 0);
    if (p->pml4_phys)
        write_cr3(p->pml4_phys);
    regs->user_rip = entry;
    regs->rcx = entry;
    regs->user_rsp = rsp;
    regs->r11 = 0x202;
    return 0;
}

static int64_t sys_execve(struct process *p, thread_t *cur, uint64_t path_addr,
                          uint64_t argv_addr, uint64_t envp_addr,
                          struct syscall_regs *regs)
{
    char upath[512];
    int r = sys_strncpy_from_user(p, upath, (const char *)(uintptr_t)path_addr,
                              sizeof(upath));
    if (r < 0)
        return r;
    char apath[512];
    r = sys_make_absolute(p, upath, apath, sizeof(apath));
    if (r < 0)
        return r;
    return sys_execve_abs(p, cur, apath, argv_addr, envp_addr, regs);
}

static int64_t sys_fork(struct process *p, struct syscall_regs *regs)
{
    struct interrupt_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.r15 = regs->r15;
    frame.r14 = regs->r14;
    frame.r13 = regs->r13;
    frame.r12 = regs->r12;
    frame.r11 = regs->r11;
    frame.r10 = regs->r10;
    frame.r9 = regs->r9;
    frame.r8 = regs->r8;
    frame.rbp = regs->rbp;
    frame.rdi = regs->rdi;
    frame.rsi = regs->rsi;
    frame.rdx = regs->rdx;
    frame.rcx = regs->rcx;
    frame.rbx = regs->rbx;
    frame.rax = regs->rax;
    frame.rip = regs->user_rip;
    frame.cs = 0x1B;
    frame.rflags = regs->r11;
    frame.rsp = regs->user_rsp;
    frame.ss = 0x23;
    uint64_t cpid = 0;
    int r = process_fork(p, &frame, &cpid);
    if (r != 0)
        return r;
    return (int64_t)cpid;
}

struct getdents_ctx {
    struct process *p;
    uint64_t buf_addr;
    uint64_t cap;
    uint64_t written;
    int legacy; /* 1 = struct linux_dirent (getdents), 0 = dirent64 */
};

static int getdents_cb(void *ctxp, const char *name, unsigned int name_len,
                       vfs_ino_t ino, uint32_t type, uint64_t pos)
{
    struct getdents_ctx *ctx = (struct getdents_ctx *)ctxp;
    (void)pos;
    /* linux_dirent: d_ino(8) d_off(8) d_reclen(2) name... NUL, d_type в последнем байте записи */
    uint64_t reclen = ctx->legacy ? ((18 + name_len + 2 + 7) & ~7ULL)
                                  : ((19 + name_len + 1 + 7) & ~7ULL);
    if (ctx->written + reclen > ctx->cap)
        return 1;
    uint64_t at = ctx->buf_addr + ctx->written;
    struct {
        uint64_t d_ino;
        int64_t d_off;
        uint16_t d_reclen;
        uint8_t d_type;
        char d_name[1];
    } hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.d_ino = ino;
    hdr.d_off = (int64_t)(ctx->written + reclen);
    hdr.d_reclen = (uint16_t)reclen;
    hdr.d_type = (uint8_t)(type <= 10 ? type : 0);
    char *tmp = (char *)malloc(reclen);
    if (!tmp)
        return 1;
    memset(tmp, 0, reclen);
    if (ctx->legacy) {
        memcpy(tmp, &hdr.d_ino, 8);
        memcpy(tmp + 8, &hdr.d_off, 8);
        memcpy(tmp + 16, &hdr.d_reclen, 2);
        memcpy(tmp + 18, name, name_len);
        tmp[reclen - 1] = (char)hdr.d_type;
    } else {
        memcpy(tmp, &hdr, 19);
        memcpy(tmp + 19, name, name_len);
    }
    int r = sys_copy_to_user(ctx->p, (void *)(uintptr_t)at, tmp, reclen);
    free(tmp);
    if (r != 0)
        return 1;
    ctx->written += reclen;
    return 0;
}

static int sys_getdents64(struct process *p, struct open_file_desc *ofd,
                          uint64_t buf_addr, uint64_t count, int legacy)
{
    if (ofd->kind != OFD_KIND_VFS)
        return -ENOTDIR;
    if (!sys_user_range_ok(p, buf_addr, count))
        return -EFAULT;
    struct getdents_ctx ctx;
    ctx.p = p;
    ctx.buf_addr = buf_addr;
    ctx.cap = count;
    ctx.written = 0;
    ctx.legacy = legacy;
    int r = vfs_iterate(ofd->vfd, &ctx, getdents_cb);
    if (r < 0 && ctx.written == 0)
        return r;
    return (int)ctx.written;
}

static int sys_stat_path(struct process *p, uint64_t path_addr,
                         uint64_t buf_addr, bool follow)
{
    char upath[256];
    int r = sys_strncpy_from_user(p, upath, (const char *)(uintptr_t)path_addr,
                              sizeof(upath));
    if (r < 0)
        return r;
    char apath[512];
    r = sys_make_absolute(p, upath, apath, sizeof(apath));
    if (r < 0)
        return r;
    struct vfs_stat st;
    r = follow ? vfs_stat(apath, &st) : vfs_lstat(apath, &st);
    if (r < 0)
        return r;
    return linux_copy_stat(p, buf_addr, &st);
}

static int sys_path_op(struct process *p, uint64_t a1, uint64_t a2,
                       uint64_t a3, int op)
{
    char upath[256];
    int r = sys_strncpy_from_user(p, upath, (const char *)(uintptr_t)a1,
                              sizeof(upath));
    if (r < 0)
        return r;
    char apath[512];
    r = sys_make_absolute(p, upath, apath, sizeof(apath));
    if (r < 0)
        return r;
    char upath2[256];
    char apath2[512];
    switch (op) {
    case SYS_mkdir:
        return vfs_mkdir(apath, (vfs_mode_t)a2);
    case SYS_rmdir:
        return vfs_rmdir(apath);
    case SYS_unlink:
        return vfs_unlink(apath);
    case SYS_access:
        return vfs_access(apath, (int)a2);
    case SYS_chmod:
        return vfs_chmod(apath, (vfs_mode_t)a2);
    case SYS_chown:
        return vfs_chown(apath, (vfs_uid_t)a2, (vfs_gid_t)a3);
    case SYS_rename:
    case SYS_link:
    case SYS_symlink: {
        r = sys_strncpy_from_user(p, upath2, (const char *)(uintptr_t)a2,
                              sizeof(upath2));
        if (r < 0)
            return r;
        r = sys_make_absolute(p, upath2, apath2, sizeof(apath2));
        if (r < 0)
            return r;
        if (op == SYS_rename)
            return vfs_rename(apath, apath2);
        if (op == SYS_link)
            return vfs_link(apath, apath2);
        return vfs_symlink(apath, apath2);
    }
    case SYS_readlink: {
        char tmp[512];
        ssize_t n = vfs_readlink(apath, tmp, sizeof(tmp) - 1);
        if (n < 0)
            return (int)n;
        tmp[n] = 0;
        return sys_copy_to_user(p, (void *)(uintptr_t)a2, tmp, (size_t)n + 1);
    }
    case SYS_chdir: {
        r = vfs_chdir(apath);
        if (r == 0)
            strncpy(p->cwd, apath, sizeof(p->cwd) - 1);
        return r;
    }
    default:
        return -ENOSYS;
    }
}

/* fcntl F_GETLK/F_SETLK/F_SETLKW: struct flock (x86_64): type@0 whence@2 start@8 len@16 pid@24, размер 32. */
static int64_t fcntl_lock(struct process *p, thread_t *cur,
                          struct open_file_desc *ofd, int cmd, uint64_t arg)
{
    if (ofd->kind != OFD_KIND_VFS || !ofd->path[0])
        return -EINVAL; /* блокировки записей только у обычных файлов */
    uint8_t fl[32];
    if (sys_copy_from_user(p, fl, (const void *)(uintptr_t)arg, sizeof(fl)) != 0)
        return -EFAULT;
    int16_t type = *(int16_t *)(fl + 0);
    int16_t whence = *(int16_t *)(fl + 2);
    int64_t start = *(int64_t *)(fl + 8);
    int64_t len = *(int64_t *)(fl + 16);
    if (type != 0 && type != 1 && type != 2) /* F_RDLCK, F_WRLCK, F_UNLCK */
        return -EINVAL;
    int64_t base;
    if (whence == 0) { /* SEEK_SET */
        base = 0;
    } else if (whence == 1) { /* SEEK_CUR */
        int64_t pos = vfs_lseek(ofd->vfd, 0, 1);
        if (pos < 0)
            return pos;
        base = pos;
    } else if (whence == 2) { /* SEEK_END */
        struct vfs_stat st;
        int r = vfs_fstat(ofd->vfd, &st);
        if (r < 0)
            return r;
        base = (int64_t)st.size;
    } else {
        return -EINVAL;
    }
    int64_t s = base + start;
    int64_t e;
    if (s < 0)
        return -EINVAL;
    if (len == 0) {
        e = INT64_MAX;
    } else if (len > 0) {
        e = (s > INT64_MAX - len) ? INT64_MAX : s + len;
    } else { /* отрицательная длина: диапазон [s+len, s) */
        if (len < -s)
            return -EINVAL;
        e = s;
        s = s + len;
    }
    uint64_t owner = p->pid;
    if (cmd == 5) { /* F_GETLK */
        struct process_lock_info c;
        if (process_lock_find_conflict(ofd->path, owner, type, s, e, &c)) {
            *(int16_t *)(fl + 0) = (int16_t)c.type;
            *(int16_t *)(fl + 2) = 0;
            *(int64_t *)(fl + 8) = c.start;
            *(int64_t *)(fl + 16) = (c.end == INT64_MAX) ? 0 : c.end - c.start;
            *(int32_t *)(fl + 24) = (int32_t)c.owner;
        } else {
            *(int16_t *)(fl + 0) = 2; /* F_UNLCK: конфликтов нет */
        }
        return sys_copy_to_user(p, (void *)(uintptr_t)arg, fl, sizeof(fl)) ? -EFAULT : 0;
    }
    if (type != 2) { /* захват: ждём (SETLKW) или сразу EAGAIN (SETLK) */
        for (;;) {
            if (!process_lock_find_conflict(ofd->path, owner, type, s, e, NULL))
                break;
            if (cmd == 6)
                return -EAGAIN;
            if (cur && signal_interruptible(cur))
                return -EINTR;
            yield_cpu();
        }
    }
    return process_lock_apply(ofd->path, owner, type, s, e);
}

/* Расширенные атрибуты (xattr) в VFS не поддерживаются. Путь проверяем на существование:
   нет пути -> ENOENT, есть -> ENOTSUP (как у ФС без xattr). follow=0 для l*-вызовов. */
static int64_t xattr_path_check(struct process *p, uint64_t path_addr, int follow)
{
    char upath[256], apath[512];
    struct vfs_stat st;
    int r;
    if (!p)
        return -EFAULT;
    r = sys_strncpy_from_user(p, upath, (const char *)(uintptr_t)path_addr, sizeof(upath));
    if (r < 0)
        return r;
    r = sys_make_absolute(p, upath, apath, sizeof(apath));
    if (r < 0)
        return r;
    r = follow ? vfs_stat(apath, &st) : vfs_lstat(apath, &st);
    if (r < 0)
        return -ENOENT;
    return -ENOTSUP;
}

static int64_t xattr_fd_check(struct process *p, uint64_t fd)
{
    if (!p || !process_fd_get(p, (int)fd))
        return -EBADF;
    return -ENOTSUP;
}

/* nodename/domainname для uname (sethostname/setdomainname). */
static char g_hostname[65] = "ultradesktop";
static char g_domainname[65];

int64_t syscall_dispatch(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5, uint64_t a6,
                         struct syscall_regs *regs)
{
    (void)a5;
    (void)a6;
    thread_t *cur = sched_get_current();
    struct process *p = cur ? cur->process : NULL;
    process_apply_creds(p);
    if (cur && regs) {
        memcpy(cur->saved_regs, regs, sizeof(cur->saved_regs));
        cur->last_syscall_nr = nr;
        ptrace_syscall_stop_hook(p, cur, regs, true, 0);
        if (cur->regs_dirty) {
            memcpy(regs, cur->saved_regs, sizeof(cur->saved_regs));
            cur->regs_dirty = false;
        }
    }
    {
        int64_t sc = seccomp_check(p, nr, a1, a2, a3, a4, a5, a6);
        if (sc != 0)
            return sc;
    }
    int64_t ret = -ENOSYS;
    switch (nr) {
    case SYS_read: {
        struct open_file_desc *ofd = process_fd_get(p, (int)a1);
        ret = ofd ? sys_read(p, ofd, a2, a3) : -EBADF;
        break;
    }
    case SYS_write: {
        struct open_file_desc *ofd = process_fd_get(p, (int)a1);
        ret = ofd ? sys_write(p, ofd, a2, a3) : -EBADF;
        break;
    }
    case SYS_open:
        ret = p ? sys_open(p, a1, a2, a3) : -EBADF;
        break;
    case SYS_close:
        ret = p ? process_fd_close(p, (int)a1) : -EBADF;
        break;
    case SYS_fstat: {
        struct open_file_desc *ofd = process_fd_get(p, (int)a1);
        ret = ofd ? sys_fstat(p, ofd, a2) : -EBADF;
        break;
    }
    case SYS_lseek: {
        struct open_file_desc *ofd = process_fd_get(p, (int)a1);
        ret = ofd ? sys_lseek(p, ofd, (int64_t)a2, a3) : -EBADF;
        break;
    }
    case SYS_mmap:
        ret = p ? sys_mmap(p, a1, a2, a3, a4, (int64_t)a5, a6) : -ENOMEM;
        break;
    case SYS_shmget:
        ret = p ? sys_shmget(p, a1, a2, a3) : -ENOMEM;
        break;
    case SYS_shmat:
        ret = p ? sys_shmat(p, a1, a2, a3) : -ENOMEM;
        break;
    case SYS_shmctl:
        ret = p ? sys_shmctl(p, a1, a2, a3) : -ENOMEM;
        break;
    case SYS_shmdt:
        ret = p ? sys_shmdt(p, a1) : -ENOMEM;
        break;
    case SYS_mprotect:
        ret = p ? process_mprotect(p, a1, a2, (uint32_t)a3) : -ENOMEM;
        break;
    case SYS_munmap:
        ret = p ? process_unmap(p, a1, a2) : -ENOMEM;
        break;
    case SYS_brk: {
        if (!p) {
            ret = -ENOMEM;
            break;
        }
        if (a1 == 0) {
            ret = (int64_t)p->brk_cur;
            break;
        }
        ret = process_brk(p, a1);
        ret = (int64_t)p->brk_cur;
        break;
    }
    case SYS_ioctl: {
        struct open_file_desc *ofd = process_fd_get(p, (int)a1);
        ret = ofd ? sys_ioctl(p, ofd, a2, a3) : -EBADF;
        break;
    }
    case SYS_execve:
        ret = p ? sys_execve(p, cur, a1, a2, a3, regs) : -EINVAL;
        if (ret == 0)
            signal_reset_on_exec(p);
        break;
    case SYS_execveat: {
        /* execveat(dirfd, path, argv, envp, flags): AT_EMPTY_PATH (0x1000) -> fexecve по fd */
        char rel[512], apath[600];
        int r;
        if (!p) {
            ret = -EINVAL;
            break;
        }
        if (a5 & ~(0x100ull | 0x1000ull)) {
            ret = -EINVAL;
            break;
        }
        r = sys_strncpy_from_user(p, rel, (const char *)(uintptr_t)a2, sizeof(rel));
        if (r < 0) {
            ret = r;
            break;
        }
        if (rel[0] == '/' || ((int64_t)a1 == -100 && rel[0])) {
            r = sys_make_absolute(p, rel, apath, sizeof(apath));
        } else if (!rel[0]) {
            struct open_file_desc *ofd = process_fd_get(p, (int)a1);
            if (!(a5 & 0x1000ull)) {
                r = -ENOENT;
            } else if (!ofd) {
                r = -EBADF;
            } else if (!ofd->path[0]) {
                r = -ENOENT;
            } else {
                strncpy(apath, ofd->path, sizeof(apath) - 1);
                apath[sizeof(apath) - 1] = 0;
                r = 0;
            }
        } else {
            struct open_file_desc *ofd = process_fd_get(p, (int)a1);
            char joined[600];
            if (!ofd) {
                r = -EBADF;
            } else if (!ofd->path[0]) {
                r = -ENOTDIR;
            } else {
                size_t dn = strlen(ofd->path);
                size_t rn = strlen(rel);
                if (dn + 1 + rn + 1 > sizeof(joined)) {
                    r = -ENAMETOOLONG;
                } else {
                    memcpy(joined, ofd->path, dn);
                    joined[dn] = '/';
                    memcpy(joined + dn + 1, rel, rn + 1);
                    r = sys_make_absolute(p, joined, apath, sizeof(apath));
                }
            }
        }
        if (r < 0) {
            ret = r;
            break;
        }
        ret = sys_execve_abs(p, cur, apath, a3, a4, regs);
        if (ret == 0)
            signal_reset_on_exec(p);
        break;
    }
    case SYS_membarrier:
        /* Барьер на все CPU требует IPI на другие процессоры, здесь их нет.
           QUERY честно возвращает 0 (команд нет), библиотеки откатываются на запасной путь. */
        if (a2 != 0) {
            ret = -EINVAL;
            break;
        }
        if ((int)a1 == 0) {
            ret = 0;
            break;
        }
        ret = -ENOSYS;
        break;
        break;
    case SYS_fork:
        ret = p ? sys_fork(p, regs) : -ENOMEM;
        break;
    case SYS_exit:
        /* Выход одного потока; последний поток процесса - как exit_group. */
        if (p && p->thread_count > 1) {
            sched_terminate_current();
            ret = 0;
            break;
        }
        /* fallthrough */
    case SYS_exit_group:
        if (p) {
            process_exit(p, (int)(a1 & 0xff));
            sched_terminate_process_threads(p);
        }
        process_apply_creds(NULL);
        sched_terminate_current();
        ret = 0;
        break;
    case SYS_wait4: {
        if (!p) {
            ret = -ECHILD;
            break;
        }
        for (;;) {
            int code = 0, sig = 0, stopsig = 0;
            uint64_t cpid = 0, cpu_ns = 0;
            int r = process_child_wait_full(p, (uint64_t)(int64_t)a1, (int)a3,
                                            &code, &cpid, &sig, &stopsig,
                                            &cpu_ns);
            if (r < 0) {
                ret = r;
                break;
            }
            if (r == 1 || r == 2) {
                int rr = fill_rusage(p, a4, cpu_ns);
                if (rr) {
                    ret = rr;
                    break;
                }
                int status = (r == 2) ? ((stopsig << 8) | 0x7f)
                                      : (sig ? sig : ((code & 0xff) << 8));
                if (a2) {
                    int cr = sys_copy_to_user(p, (void *)(uintptr_t)a2, &status,
                                              sizeof(status));
                    ret = cr != 0 ? cr : (int64_t)cpid;
                } else {
                    ret = (int64_t)cpid;
                }
                break;
            }
            if (a3 & 1) { /* WNOHANG */
                ret = 0;
                break;
            }
            if (signal_interruptible(cur)) {
                ret = -EINTR;
                break;
            }
            yield_cpu();
        }
        break;
    }
    case SYS_waitid: {
        /* waitid(idtype, id, infop, options, rusage). */
        if (!p) {
            ret = -ECHILD;
            break;
        }
        const int wid_type = (int)a1;
        const uint64_t wid = a2;
        const uint64_t winfop = a3;
        const int wopts = (int)a4;
        const int WI_NOHANG = 0x1, WI_STOPPED = 0x2, WI_EXITED = 0x4,
                  WI_CONTINUED = 0x8, WI_NOWAIT = 0x01000000;
        if (!(wopts & (WI_EXITED | WI_STOPPED | WI_CONTINUED)) ||
            (wopts & ~(WI_NOHANG | WI_STOPPED | WI_EXITED | WI_CONTINUED |
                       WI_NOWAIT))) {
            ret = -EINVAL;
            break;
        }
        uint64_t wpid;
        if (wid_type == 0) { /* P_ALL */
            wpid = (uint64_t)-1;
        } else if (wid_type == 1) { /* P_PID */
            if (wid == 0) {
                ret = -ECHILD;
                break;
            }
            wpid = wid;
        } else if (wid_type == 2) { /* P_PGID: 0 = группа вызывающего */
            wpid = wid ? (uint64_t)-(int64_t)wid : 0;
        } else {
            ret = -EINVAL;
            break;
        }
        for (;;) {
            int code = 0, sig = 0, stopsig = 0;
            uint64_t cpid = 0, cpu_ns = 0;
            int popts = (wopts & (WI_NOHANG | WI_STOPPED)) |
                        ((wopts & WI_NOWAIT) ? PROCESS_WAIT_NOWAIT : 0);
            int r = process_child_wait_full(p, wpid, popts, &code, &cpid, &sig,
                                            &stopsig, &cpu_ns);
            if (r < 0) {
                ret = r;
                break;
            }
            unsigned char info[128];
            memset(info, 0, sizeof(info));
            if (r == 0) { /* ничего не готово */
                if (wopts & WI_NOHANG) {
                    ret = 0;
                    if (winfop) {
                        int cr = sys_copy_to_user(p, (void *)(uintptr_t)winfop,
                                                  info, sizeof(info));
                        if (cr != 0)
                            ret = -EFAULT;
                    }
                    break;
                }
                if (signal_interruptible(cur)) {
                    ret = -EINTR;
                    break;
                }
                yield_cpu();
                continue;
            }
            /* si_signo, si_errno, si_code, si_pid, si_uid, si_status */
            int32_t *si = (int32_t *)info;
            int32_t si_code, si_status;
            if (r == 2) { /* остановлен (CLD_STOPPED) */
                si_code = 5;
                si_status = stopsig;
            } else if (sig) { /* убит сигналом (CLD_KILLED) */
                si_code = 2;
                si_status = sig;
            } else { /* завершён (CLD_EXITED) */
                si_code = 1;
                si_status = code & 0xff;
            }
            si[0] = 17; /* SIGCHLD */
            si[2] = si_code;
            si[4] = (int32_t)cpid;
            si[6] = si_status;
            ret = fill_rusage(p, a5, cpu_ns);
            if (ret == 0 && winfop) {
                int cr = sys_copy_to_user(p, (void *)(uintptr_t)winfop, info,
                                          sizeof(info));
                if (cr != 0)
                    ret = -EFAULT;
            }
            break;
        }
        break;
    }
    case SYS_dup3: {
        /* dup3(oldfd, newfd, flags): в отличие от dup2, oldfd == newfd -> EINVAL. */
        if (!p) {
            ret = -EBADF;
            break;
        }
        const int d_old = (int)a1, d_new = (int)a2, d_flags = (int)a3;
        if (d_old == d_new || (d_flags & ~O_CLOEXEC)) {
            ret = -EINVAL;
            break;
        }
        int dr = process_fd_dup2(p, d_old, d_new);
        if (dr >= 0 && (d_flags & O_CLOEXEC))
            p->fd_cloexec[d_new] = 1; /* FD_CLOEXEC только у нового fd */
        ret = dr;
        break;
    }
    case SYS_fsync:
    case SYS_fdatasync: {
        struct open_file_desc *sfd = p ? process_fd_get(p, (int)a1) : NULL;
        if (!sfd) {
            ret = -EBADF;
            break;
        }
        if (sfd->kind != OFD_KIND_VFS) { /* у pipe/сокета нет синхронизации */
            ret = -EINVAL;
            break;
        }
        ret = vfs_fsync(sfd->vfd);
        break;
    }
    case SYS_getpid:
        ret = p ? (int64_t)p->pid : 0;
        break;
    case SYS_gettid:
        ret = cur ? (int64_t)cur->tid : 0;
        break;
    case SYS_getuid:
        ret = p ? p->cred.uid : 0;
        break;
    case SYS_geteuid:
        ret = p ? p->cred.euid : 0;
        break;
    case SYS_getgid:
        ret = p ? p->cred.gid : 0;
        break;
    case SYS_getegid:
        ret = p ? p->cred.egid : 0;
        break;
    case SYS_setuid:
        if (!p) {
            ret = -EPERM;
            break;
        }
        if (p->cred.euid == 0 || (vfs_uid_t)a1 == p->cred.euid ||
            (vfs_uid_t)a1 == p->cred.uid) {
            p->cred.uid = (vfs_uid_t)a1;
            p->cred.euid = (vfs_uid_t)a1;
            process_apply_creds(p);
            ret = 0;
        } else {
            ret = -EPERM;
        }
        break;
    case SYS_setgid:
        if (!p) {
            ret = -EPERM;
            break;
        }
        if (p->cred.egid == 0 || (vfs_gid_t)a1 == p->cred.egid ||
            (vfs_gid_t)a1 == p->cred.gid) {
            p->cred.gid = (vfs_gid_t)a1;
            p->cred.egid = (vfs_gid_t)a1;
            process_apply_creds(p);
            ret = 0;
        } else {
            ret = -EPERM;
        }
        break;
    case SYS_sched_yield:
        yield_cpu();
        ret = 0;
        break;
    case SYS_clock_gettime: {
        struct {
            int64_t sec;
            int64_t nsec;
        } ts;
        /* CLOCK_REALTIME(0), REALTIME_COARSE(5), TAI(11) - настенное время; остальные - монотонные */
        uint64_t now = (a1 == 0 || a1 == 5 || a1 == 11) ? sys_realtime_ns() : sched_get_time_ns();
        ts.sec = (int64_t)(now / 1000000000ULL);
        ts.nsec = (int64_t)(now % 1000000000ULL);
        ret = sys_copy_to_user(p, (void *)(uintptr_t)a2, &ts, sizeof(ts));
        break;
    }
    case SYS_gettimeofday: {
        struct {
            int64_t sec;
            int64_t usec;
        } tv;
        uint64_t now = sys_realtime_ns();
        tv.sec = (int64_t)(now / 1000000000ULL);
        tv.usec = (int64_t)((now % 1000000000ULL) / 1000);
        ret = sys_copy_to_user(p, (void *)(uintptr_t)a1, &tv, sizeof(tv));
        if (ret == 0 && a2) {
            uint64_t zero2[2] = {0, 0};
            if (sys_copy_to_user(p, (void *)(uintptr_t)a2, zero2, 16) != 0)
                ret = -EFAULT;
        }
        break;
    }
    case SYS_nanosleep: {
        struct {
            int64_t sec;
            int64_t nsec;
        } req, rem;
        memset(&rem, 0, sizeof(rem));
        ret = sys_copy_from_user(p, &req, (const void *)(uintptr_t)a1, sizeof(req));
        if (ret == 0) {
            uint64_t ms = 0;
            if (req.sec > 0)
                ms += (uint64_t)req.sec * 1000ULL;
            if (req.nsec > 0)
                ms += (uint64_t)(req.nsec / 1000000);
            {
                uint64_t dl = sched_get_time_ns() + ms * 1000000ULL;
                ret = 0;
                while (sched_get_time_ns() < dl) {
                    uint64_t left_ms;
                    if (signal_interruptible(cur)) {
                        ret = -EINTR;
                        break;
                    }
                    left_ms = (dl - sched_get_time_ns()) / 1000000ULL;
                    sched_sleep_ms(left_ms > 10 ? 10 : (left_ms ? left_ms : 1));
                }
                if (ret == -EINTR) {
                    uint64_t left_ns = dl > sched_get_time_ns()
                                           ? dl - sched_get_time_ns()
                                           : 0;
                    rem.sec = (int64_t)(left_ns / 1000000000ULL);
                    rem.nsec = (int64_t)(left_ns % 1000000000ULL);
                }
            }
            if (a2)
                sys_copy_to_user(p, (void *)(uintptr_t)a2, &rem, sizeof(rem));
        }
        break;
    }
    case SYS_dup:
        ret = p ? process_fd_dup(p, (int)a1) : -EBADF;
        break;
    case SYS_dup2:
        ret = p ? process_fd_dup2(p, (int)a1, (int)a2) : -EBADF;
        break;
    case SYS_fcntl: {
        struct open_file_desc *ofd = process_fd_get(p, (int)a1);
        if (!ofd) {
            ret = -EBADF;
            break;
        }
        uint64_t cmd = a2;
        if (cmd == 1) { /* F_GETFD */
            ret = p->fd_cloexec[(int)a1] ? 1 : 0;
        } else if (cmd == 2) { /* F_SETFD: бит только у этого fd */
            p->fd_cloexec[(int)a1] = (a3 & 1) ? 1 : 0;
            ret = 0;
        } else if (cmd == 3) { /* F_GETFL */
            ret = (int64_t)(ofd->flags & ~OFD_CLOEXEC);
        } else if (cmd == 4) { /* F_SETFL: только O_NONBLOCK реально применим */
            uint32_t want = (uint32_t)a3;
            if ((want & O_NONBLOCK) && !(ofd->flags & O_NONBLOCK)) {
                ofd->flags |= O_NONBLOCK;
                if (ofd->kind == OFD_KIND_SOCKET)
                    sock_set_nonblock(ofd, true);
            } else if (!(want & O_NONBLOCK) && (ofd->flags & O_NONBLOCK)) {
                ofd->flags &= ~O_NONBLOCK;
                if (ofd->kind == OFD_KIND_SOCKET)
                    sock_set_nonblock(ofd, false);
            }
            ret = 0;
        } else if (cmd == 0 || cmd == 1030) { /* F_DUPFD[_CLOEXEC] */
            int want_min = (int)a3;
            int nfd = process_fd_dup(p, (int)a1);
            while (nfd >= 0 && nfd < want_min) {
                int nf = process_fd_dup(p, (int)a1);
                process_fd_close(p, nfd);
                nfd = nf;
            }
            if (nfd >= 0 && cmd == 1030)
                p->fd_cloexec[nfd] = 1; /* FD_CLOEXEC только у нового fd */
            ret = nfd;
        } else if (cmd == 5 || cmd == 6 || cmd == 7) { /* F_GETLK/F_SETLK/F_SETLKW */
            ret = fcntl_lock(p, cur, ofd, (int)cmd, a3);
        } else if (cmd == 1033) { /* F_ADD_SEALS (memfd) */
            if (ofd->kind != OFD_KIND_MEMFD) {
                ret = -EBADF;
            } else {
                struct memfd_obj *o = (struct memfd_obj *)ofd->obj;
                int seals = (int)a3;
                if ((seals & 0x8) && o->size &&
                    (o->seals & 0x2)) { /* WRITE при SHRINK-свёрнутом виде */
                    ret = -EBADF;
                } else {
                    o->seals |= seals;
                    ret = 0;
                }
            }
        } else if (cmd == 1034) { /* F_GET_SEALS */
            if (ofd->kind != OFD_KIND_MEMFD)
                ret = -EBADF;
            else
                ret = ((struct memfd_obj *)ofd->obj)->seals;
        } else {
            ret = -ENOSYS;
        }
        break;
    }
    case SYS_access:
    case SYS_mkdir:
    case SYS_rmdir:
    case SYS_unlink:
    case SYS_chmod:
    case SYS_chown:
    case SYS_rename:
    case SYS_link:
    case SYS_symlink:
    case SYS_readlink:
    case SYS_chdir:
        ret = p ? sys_path_op(p, a1, a2, a3, (int)nr) : -ENOENT;
        break;
    case SYS_getcwd: {
        if (!p) {
            ret = -ENOENT;
            break;
        }
        if (!sys_user_range_ok(p, a1, a2 ? a2 : 1)) {
            ret = -EFAULT;
            break;
        }
        size_t n = strlen(p->cwd) + 1;
        if (a2 && n > a2) {
            ret = -ERANGE;
            break;
        }
        ret = sys_copy_to_user(p, (void *)(uintptr_t)a1, p->cwd, n);
        if (ret == 0)
            ret = (int64_t)(n - 1);
        break;
    }
    case SYS_stat:
        ret = p ? sys_stat_path(p, a1, a2, true) : -ENOENT;
        break;
    case SYS_lstat:
        ret = p ? sys_stat_path(p, a1, a2, false) : -ENOENT;
        break;
    case SYS_ftruncate: {
        struct open_file_desc *ofd = process_fd_get(p, (int)a1);
        if (!ofd)
            ret = -EBADF;
        else if (ofd->kind == OFD_KIND_MEMFD)
            ret = memfd_truncate_obj((struct memfd_obj *)ofd->obj, a2);
        else if (ofd->kind == OFD_KIND_VFS && ofd->path[0]) {
            if ((ofd->flags & O_ACCMODE) == O_RDONLY || (int64_t)a2 < 0)
                ret = -EINVAL;
            else
                ret = vfs_truncate(ofd->path, a2);
        } else
            ret = -EINVAL;
        break;
    }
    case SYS_sync:
        vfs_sync();
        ret = 0;
        break;
    case SYS_kill:
        ret = sys_kill_pid(p, cur, a1, a2, -1 /* SI_USER */, 0);
        break;
    case SYS_getpgid:
        ret = sys_getpgid(p, a1);
        break;
    case SYS_getpgrp:
        ret = sys_getpgrp(p);
        break;
    case SYS_getsid:
        ret = sys_getsid(p, a1);
        break;
    case SYS_setsid:
        ret = sys_setsid(p);
        break;
    case SYS_setpgid:
        ret = sys_setpgid(p, a1, a2);
        break;
    case SYS_tkill: {
        thread_t *t = sched_get_by_tid(a1);
        ret = (t && t->process) ? sys_kill_pid(p, cur, t->process->pid, a2,
                                               -1, 0)
                                : -ESRCH;
        break;
    }
    case SYS_tgkill: {
        thread_t *t = sched_get_by_tid(a2);
        ret = (t && t->process && t->process->pid == a1)
                  ? sys_kill_pid(p, cur, a1, a3, -1, 0)
                  : -ESRCH;
        break;
    }
    case SYS_rt_sigaction:
        ret = sys_rt_sigaction(p, a1, a2, a3, a4);
        break;
    case SYS_rt_sigprocmask:
        ret = sys_rt_sigprocmask(p, cur, a1, a2, a3, a4);
        break;
    case SYS_rt_sigreturn:
        ret = sys_rt_sigreturn(p, cur, regs);
        break;
    case SYS_rt_sigpending:
        ret = sys_rt_sigpending(p, cur, a1, a2);
        break;
    case SYS_rt_sigsuspend:
        ret = sys_rt_sigsuspend(p, cur, a1, a2);
        break;
    case SYS_rt_sigtimedwait:
        ret = sys_rt_sigtimedwait(p, cur, a1, a2, a3, a4);
        break;
    case SYS_rt_sigqueueinfo:
        ret = sys_rt_sigqueueinfo(p, a1, a2, a3);
        break;
    case SYS_sigaltstack:
        ret = sys_sigaltstack(p, a1, a2);
        break;
    case SYS_arch_prctl: {
        if (!cur) {
            ret = -EINVAL;
            break;
        }
        if (a1 == ARCH_SET_FS) {
            cur->fs_base = a2;
            wrmsr(MSR_FS_BASE, a2);
            ret = 0;
        } else if (a1 == ARCH_SET_GS) {
            /* В системном вызове активен GS ядра, пользовательский - в KERNEL_GS_BASE */
            cur->gs_base = a2;
            wrmsr(MSR_KERNEL_GS_BASE, a2);
            ret = 0;
        } else if (a1 == ARCH_GET_FS) {
            ret = sys_copy_to_user(p, (void *)(uintptr_t)a2, &cur->fs_base, 8);
        } else if (a1 == ARCH_GET_GS) {
            ret = sys_copy_to_user(p, (void *)(uintptr_t)a2, &cur->gs_base, 8);
        } else {
            ret = -EINVAL;
        }
        break;
    }
    case SYS_getdents64: {
        struct open_file_desc *ofd = process_fd_get(p, (int)a1);
        ret = ofd ? sys_getdents64(p, ofd, a2, a3, 0) : -EBADF;
        break;
    }
    case SYS_getdents: {
        struct open_file_desc *ofd = p ? process_fd_get(p, (int)a1) : NULL;
        ret = ofd ? sys_getdents64(p, ofd, a2, a3, 1) : -EBADF;
        break;
    }
    case SYS_pipe:
        ret = p ? sys_pipe2(p, a1, 0) : -EFAULT;
        break;
    case SYS_pipe2:
        ret = p ? sys_pipe2(p, a1, a2) : -EFAULT;
        break;
    case SYS_uname: {
        char uts[65 * 6];
        memset(uts, 0, sizeof(uts));
        memcpy(uts + 0 * 65, "UltraDesktop", 12);
        memcpy(uts + 1 * 65, g_hostname, strlen(g_hostname));
        memcpy(uts + 2 * 65, "0.1", 3);
        memcpy(uts + 4 * 65, "x86_64", 6);
        memcpy(uts + 5 * 65, g_domainname, strlen(g_domainname));
        ret = sys_copy_to_user(p, (void *)(uintptr_t)a1, uts, sizeof(uts));
        break;
    }
    case SYS_getppid:
        ret = p ? (int64_t)p->ppid : 0;
        break;
    case SYS_times: {
        /* struct tms: 4 x clock_t (USER_HZ = 100). Возвращает тики от старта. */
        int64_t tms[4];
        uint64_t now = sched_get_time_ns();
        tms[0] = (int64_t)((p ? p->cpu_ns : 0) / 10000000ULL);
        tms[1] = 0;
        tms[2] = (int64_t)((p ? p->child_cpu_ns : 0) / 10000000ULL);
        tms[3] = 0;
        ret = (int64_t)(now / 10000000ULL);
        if (a1 && sys_copy_to_user(p, (void *)(uintptr_t)a1, tms, sizeof(tms)) != 0)
            ret = -EFAULT;
        break;
    }
    case SYS_getrusage: {
        /* RUSAGE_SELF=0, RUSAGE_CHILDREN=-1, RUSAGE_THREAD=1 */
        int who = (int)a1;
        if (!p) {
            ret = -EINVAL;
            break;
        }
        if (who == 0 || who == 1)
            ret = fill_rusage(p, a2, p->cpu_ns);
        else if (who == -1)
            ret = fill_rusage(p, a2, p->child_cpu_ns);
        else
            ret = -EINVAL;
        break;
    }
    case SYS_sysinfo: {
        /* struct sysinfo (x86_64, 112 Б). Память в байтах, mem_unit = 1. */
        uint8_t si[112];
        memset(si, 0, sizeof(si));
        uint64_t up = sched_get_time_ns() / 1000000000ULL;
        uint64_t total = (uint64_t)pmm_total_pages() * 4096ULL;
        uint64_t freeb = (uint64_t)pmm_free_pages_count() * 4096ULL;
        uint16_t procs = 0;
        uint32_t unit = 1;
        memcpy(si + 0, &up, 8);
        memcpy(si + 32, &total, 8);
        memcpy(si + 40, &freeb, 8);
        memcpy(si + 80, &procs, 2);
        memcpy(si + 104, &unit, 4);
        ret = sys_copy_to_user(p, (void *)(uintptr_t)a1, si, sizeof(si)) ? -EFAULT : 0;
        break;
    }
    case SYS_readahead:
        /* Подсказка ядру: данные не кешируем, просто проверяем fd. */
        ret = p ? (process_fd_get(p, (int)a1) ? 0 : -EBADF) : -EBADF;
        break;
    case SYS_preadv:
    case SYS_pwritev:
    case SYS_preadv2:
    case SYS_pwritev2: {
        /* pos_l (a4) и pos_h (a5) склеиваются в 64-битное смещение. -1 = текущая позиция. */
        int64_t pos = (int64_t)(((uint64_t)(uint32_t)a4) | (((uint64_t)(uint32_t)a5) << 32));
        int is_write = (nr == SYS_pwritev || nr == SYS_pwritev2);
        if (!p) {
            ret = -EBADF;
            break;
        }
        if (pos < -1) {
            ret = -EINVAL;
            break;
        }
        ret = sys_readv(p, a1, a2, a3, is_write, pos);
        break;
    }
    case SYS_close_range: {
        /* close_range(first, last, flags): CLOSE_RANGE_UNSHARE=2, CLOSE_RANGE_CLOEXEC=4 */
        uint32_t first = (uint32_t)a1;
        uint32_t last = (uint32_t)a2;
        unsigned fl = (unsigned)a3;
        if (!p) {
            ret = -EBADF;
            break;
        }
        if (fl & ~(2u | 4u)) {
            ret = -EINVAL;
            break;
        }
        if (first > last) {
            ret = -EINVAL;
            break;
        }
        if (last >= PROCESS_MAX_FDS)
            last = PROCESS_MAX_FDS - 1;
        for (uint32_t i = first; i <= last && i < PROCESS_MAX_FDS; i++) {
            if (!process_fd_get(p, (int)i))
                continue;
            if (fl & 4u)
                p->fd_cloexec[i] = 1;
            else
                process_fd_close(p, (int)i);
        }
        ret = 0;
        break;
    }
    case SYS_openat2: {
        /* openat2(dirfd, path, struct open_how *how, size): {flags, mode, resolve} */
        struct {
            uint64_t flags;
            uint64_t mode;
            uint64_t resolve;
        } how;
        if (!p) {
            ret = -EBADF;
            break;
        }
        if (a4 < sizeof(how)) {
            ret = -EINVAL;
            break;
        }
        if (sys_copy_from_user(p, &how, (const void *)(uintptr_t)a3, sizeof(how)) != 0) {
            ret = -EFAULT;
            break;
        }
        /* RESOLVE_* (ограничения обхода путей) не реализованы: отказываем явно. */
        if (how.resolve) {
            ret = -EINVAL;
            break;
        }
        ret = sys_openat(p, a1, a2, how.flags, how.mode);
        break;
    }
    case SYS_faccessat2: {
        /* faccessat2(dirfd, path, mode, flags): AT_EACCESS (0x200) принимаем как no-op. */
        const uint64_t allowed = 0x100ULL | 0x200ULL | 0x1000ULL;
        if (!p) {
            ret = -EBADF;
            break;
        }
        if (a4 & ~allowed) {
            ret = -EINVAL;
            break;
        }
        ret = sys_at_common(p, SYS_faccessat, a1, a2, a3, a4 & ~0x200ULL, a5, a6);
        break;
    }
    case SYS_time: {
        int64_t sec = (int64_t)(sys_realtime_ns() / 1000000000ULL);
        ret = sec;
        if (a1 && sys_copy_to_user(p, (void *)(uintptr_t)a1, &sec, sizeof(sec)) != 0)
            ret = -EFAULT;
        break;
    }
    case SYS_settimeofday: {
        /* Только root. Микросекунды не сохраняются: база времени в секундах. */
        int64_t tv[2];
        if (!p || p->cred.euid != 0) {
            ret = -EPERM;
            break;
        }
        if (!a1) {
            ret = 0;
            break;
        }
        if (sys_copy_from_user(p, tv, (const void *)(uintptr_t)a1, sizeof(tv)) != 0) {
            ret = -EFAULT;
            break;
        }
        if (tv[0] < 0 || tv[1] < 0 || tv[1] >= 1000000) {
            ret = -EINVAL;
            break;
        }
        time_set_realtime_epoch(tv[0]);
        ret = 0;
        break;
    }
    case SYS_sched_getparam: {
        /* Приоритеты реального времени не ведутся: sched_priority = 0 (SCHED_OTHER). */
        int32_t prio = 0;
        if (!p || ((uint32_t)a1 != 0 && (uint32_t)a1 != (uint32_t)p->pid)) {
            ret = -ESRCH;
            break;
        }
        if (!a2) {
            ret = -EINVAL;
            break;
        }
        ret = sys_copy_to_user(p, (void *)(uintptr_t)a2, &prio, sizeof(prio)) ? -EFAULT : 0;
        break;
    }
    case SYS_capget: {
        /* capget/capset версии 3 (2 x 32-бит структуры данных). Поддерживаем только себя. */
        uint32_t hdr[2];
        uint32_t data[6];
        if (!p) {
            ret = -ESRCH;
            break;
        }
        if (sys_copy_from_user(p, hdr, (const void *)(uintptr_t)a1, sizeof(hdr)) != 0) {
            ret = -EFAULT;
            break;
        }
        if (hdr[0] != 0x20080522u) { /* _LINUX_CAPABILITY_VERSION_3: сообщаем версию и EINVAL */
            hdr[0] = 0x20080522u;
            ret = sys_copy_to_user(p, (void *)(uintptr_t)a1, hdr, sizeof(hdr)) ? -EFAULT : -EINVAL;
            break;
        }
        if ((int32_t)hdr[1] != 0 && (int32_t)hdr[1] != (int32_t)p->pid) {
            ret = -ESRCH;
            break;
        }
        memset(data, 0, sizeof(data));
        if (p->cred.euid == 0)
            for (int i = 0; i < 6; i++)
                data[i] = 0xffffffffu;
        ret = 0;
        if (a2 && sys_copy_to_user(p, (void *)(uintptr_t)a2, data, sizeof(data)) != 0)
            ret = -EFAULT;
        break;
    }
    case SYS_capset: {
        /* Наборы capability не ведутся: менять их может только root, и это no-op. */
        uint32_t hdr[2];
        if (!p) {
            ret = -EPERM;
            break;
        }
        if (sys_copy_from_user(p, hdr, (const void *)(uintptr_t)a1, sizeof(hdr)) != 0) {
            ret = -EFAULT;
            break;
        }
        if (hdr[0] != 0x20080522u) {
            ret = -EINVAL;
            break;
        }
        if ((int32_t)hdr[1] != 0 && (int32_t)hdr[1] != (int32_t)p->pid) {
            ret = -ESRCH;
            break;
        }
        ret = (p->cred.euid != 0) ? -EPERM : 0;
        break;
    }
    case SYS_umask:
        ret = (int64_t)vfs_umask_set((uint32_t)a1);
        break;
    case SYS_creat:
        /* creat(path, mode) == open(path, O_CREAT|O_WRONLY|O_TRUNC, mode) */
        ret = p ? sys_open(p, a1, 0x241, a2) : -EBADF;
        break;
    case SYS_mknod:
        /* mknod(path, mode, dev) == mknodat(AT_FDCWD, path, mode, dev) */
        ret = p ? sys_at_common(p, SYS_mknodat, (uint64_t)-100LL, a1, a2, a3, 0, 0) : -EFAULT;
        break;
    case SYS_truncate: {
        char upath[256], apath[512];
        int r;
        if (!p) {
            ret = -EFAULT;
            break;
        }
        r = sys_strncpy_from_user(p, upath, (const char *)(uintptr_t)a1, sizeof(upath));
        if (r < 0) {
            ret = r;
            break;
        }
        r = sys_make_absolute(p, upath, apath, sizeof(apath));
        if (r < 0) {
            ret = r;
            break;
        }
        ret = ((int64_t)a2 < 0) ? -EINVAL : vfs_truncate(apath, a2);
        break;
    }
    case SYS_fchdir: {
        struct open_file_desc *ofd = p ? process_fd_get(p, (int)a1) : NULL;
        if (!ofd) {
            ret = -EBADF;
            break;
        }
        if (ofd->kind != OFD_KIND_VFS || !ofd->path[0]) {
            ret = -ENOTDIR;
            break;
        }
        ret = vfs_chdir(ofd->path);
        if (ret == 0) {
            strncpy(p->cwd, ofd->path, sizeof(p->cwd) - 1);
            p->cwd[sizeof(p->cwd) - 1] = 0;
        }
        break;
    }
    case SYS_fchmod:
    case SYS_fchown: {
        struct open_file_desc *ofd = p ? process_fd_get(p, (int)a1) : NULL;
        if (!ofd || ofd->kind != OFD_KIND_VFS || !ofd->path[0]) {
            ret = -EBADF;
            break;
        }
        ret = (nr == SYS_fchmod) ? vfs_chmod(ofd->path, (vfs_mode_t)a2)
                                 : vfs_chown(ofd->path, (vfs_uid_t)a2, (vfs_gid_t)a3);
        break;
    }
    case SYS_lchown: {
        /* Символическая ссылка: владелец самой ссылки не ведётся, цель не трогаем (no-op). */
        char upath[256], apath[512];
        struct vfs_stat st;
        int r;
        if (!p) {
            ret = -EFAULT;
            break;
        }
        r = sys_strncpy_from_user(p, upath, (const char *)(uintptr_t)a1, sizeof(upath));
        if (r < 0) {
            ret = r;
            break;
        }
        r = sys_make_absolute(p, upath, apath, sizeof(apath));
        if (r < 0) {
            ret = r;
            break;
        }
        if (vfs_lstat(apath, &st) == 0 && (st.mode & S_IFMT) == S_IFLNK) {
            ret = 0;
            break;
        }
        ret = vfs_chown(apath, (vfs_uid_t)a2, (vfs_gid_t)a3);
        break;
    }
    case SYS_setresuid:
    case SYS_setresgid: {
        /* -1 = не менять. Без root новые значения - из real/effective (saved не ведётся). */
        int is_uid = (nr == SYS_setresuid);
        int32_t rv = (int32_t)a1;
        int32_t ev = (int32_t)a2;
        int32_t sv = (int32_t)a3;
        uint32_t r_old, e_old;
        if (!p) {
            ret = -EPERM;
            break;
        }
        r_old = is_uid ? (uint32_t)p->cred.uid : (uint32_t)p->cred.gid;
        e_old = is_uid ? (uint32_t)p->cred.euid : (uint32_t)p->cred.egid;
        if (p->cred.euid != 0) {
            int32_t vals[3] = {rv, ev, sv};
            for (int i = 0; i < 3; i++) {
                if (vals[i] != -1 && (uint32_t)vals[i] != r_old && (uint32_t)vals[i] != e_old) {
                    ret = -EPERM;
                    break;
                }
            }
            if (ret == -EPERM)
                break;
        }
        if (rv != -1) {
            if (is_uid) p->cred.uid = (vfs_uid_t)rv;
            else        p->cred.gid = (vfs_gid_t)rv;
        }
        if (ev != -1) {
            if (is_uid) p->cred.euid = (vfs_uid_t)ev;
            else        p->cred.egid = (vfs_gid_t)ev;
        }
        ret = 0;
        break;
    }
    case SYS_getresuid:
    case SYS_getresgid: {
        uint32_t v[3];
        if (!p) {
            ret = -EFAULT;
            break;
        }
        if (nr == SYS_getresuid) {
            v[0] = (uint32_t)p->cred.uid;
            v[1] = (uint32_t)p->cred.euid;
        } else {
            v[0] = (uint32_t)p->cred.gid;
            v[1] = (uint32_t)p->cred.egid;
        }
        v[2] = v[1]; /* saved ID не ведётся: равен effective */
        if (sys_copy_to_user(p, (void *)(uintptr_t)a1, &v[0], 4) != 0 ||
            sys_copy_to_user(p, (void *)(uintptr_t)a2, &v[1], 4) != 0 ||
            sys_copy_to_user(p, (void *)(uintptr_t)a3, &v[2], 4) != 0)
            ret = -EFAULT;
        else
            ret = 0;
        break;
    }
    case SYS_setfsuid:
        /* fsuid не отдельный: всегда равен euid, возвращаем текущее значение */
        ret = p ? (int64_t)p->cred.euid : 0;
        break;
    case SYS_setfsgid:
        ret = p ? (int64_t)p->cred.egid : 0;
        break;
    case SYS_pause:
        /* Ждём любого доставленного сигнала, как и в fcntl_lock (опрос + yield). */
        for (;;) {
            if (cur && signal_interruptible(cur)) {
                ret = -EINTR;
                break;
            }
            yield_cpu();
        }
        break;
    case SYS_sched_get_priority_max:
    case SYS_sched_get_priority_min: {
        /* SCHED_OTHER(0): 0; SCHED_FIFO(1)/SCHED_RR(2): 1..99 */
        int pol = (int)a1;
        if (pol == 0)
            ret = 0;
        else if (pol == 1 || pol == 2)
            ret = (nr == SYS_sched_get_priority_max) ? 99 : 1;
        else
            ret = -EINVAL;
        break;
    }
    case SYS_fadvise64:
    case SYS_sync_file_range:
        /* Подсказки кэша не используются: проверяем только fd. */
        ret = (p && process_fd_get(p, (int)a1)) ? 0 : -EBADF;
        break;
    case SYS_msync: {
        /* MS_ASYNC=1, MS_INVALIDATE=2, MS_SYNC=4. Запись на диск не делается:
           память mmap уже согласована, проверяем выравнивание, флаги и диапазон. */
        if (!p || (a1 & 0xfffull) || (a3 & ~7ull) || ((a3 & 1) && (a3 & 4))) {
            ret = -EINVAL;
            break;
        }
        ret = (a2 == 0 || sys_user_range_ok(p, a1, a2)) ? 0 : -ENOMEM;
        break;
    }
    case SYS_syslog: {
        /* SYSLOG_ACTION: 0 close, 1 open, 2-4 read, 5-8 управление консолью, 9-10 размеры.
           Буфер журнала ядра пользователю не отдаётся: чтение возвращает 0 байт. */
        int type = (int)a1;
        if (type < 0 || type > 10) {
            ret = -EINVAL;
            break;
        }
        if (type >= 5 && type <= 8 && (!p || p->cred.euid != 0)) {
            ret = -EPERM;
            break;
        }
        if (type >= 2 && type <= 4) {
            if (!a2 && (int64_t)a3 != 0) {
                ret = -EFAULT;
                break;
            }
            if ((int64_t)a3 < 0) {
                ret = -EINVAL;
                break;
            }
            ret = 0;
            break;
        }
        ret = 0;
        break;
    }
    case SYS_sched_setparam: {
        /* Приоритеты не ведутся: только SCHED_OTHER с priority 0, только себя. */
        int32_t prio;
        if (!p || ((uint32_t)a1 != 0 && (uint32_t)a1 != (uint32_t)p->pid)) {
            ret = -ESRCH;
            break;
        }
        if (!a2 || sys_copy_from_user(p, &prio, (const void *)(uintptr_t)a2, sizeof(prio)) != 0) {
            ret = -EFAULT;
            break;
        }
        ret = (prio == 0) ? 0 : -EINVAL;
        break;
    }
    case SYS_sched_setscheduler: {
        /* policy -1 = только получить. Политик реального времени нет (SCHED_FIFO/RR -> EPERM). */
        int policy = (int)a2;
        int32_t prio;
        if (!p || ((uint32_t)a1 != 0 && (uint32_t)a1 != (uint32_t)p->pid)) {
            ret = -ESRCH;
            break;
        }
        if (policy == -1) {
            ret = 0;
            break;
        }
        if (!a3 || sys_copy_from_user(p, &prio, (const void *)(uintptr_t)a3, sizeof(prio)) != 0) {
            ret = -EFAULT;
            break;
        }
        if (policy == 0) {
            ret = (prio == 0) ? 0 : -EINVAL;
        } else if (policy == 1 || policy == 2) {
            ret = -EPERM;
        } else {
            ret = -EINVAL;
        }
        break;
    }
    case SYS_sched_getscheduler:
        if (!p || ((uint32_t)a1 != 0 && (uint32_t)a1 != (uint32_t)p->pid))
            ret = -ESRCH;
        else
            ret = 0; /* SCHED_OTHER */
        break;
    case SYS_sched_rr_get_interval: {
        /* Квант времени для SCHED_OTHER равен 0 (как в Linux). */
        int64_t ts[2] = {0, 0};
        if (!p || ((uint32_t)a1 != 0 && (uint32_t)a1 != (uint32_t)p->pid)) {
            ret = -ESRCH;
            break;
        }
        ret = a2 && sys_copy_to_user(p, (void *)(uintptr_t)a2, ts, sizeof(ts)) ? -EFAULT : 0;
        break;
    }
    case SYS_sched_setattr: {
        /* struct sched_attr: size(4) policy(4) flags(8) nice(4) priority(4) ... */
        uint32_t policy;
        if (!p || ((uint32_t)a1 != 0 && (uint32_t)a1 != (uint32_t)p->pid)) {
            ret = -ESRCH;
            break;
        }
        if (!a2 || sys_copy_from_user(p, &policy, (const void *)(uintptr_t)a2 + 4, 4) != 0) {
            ret = -EFAULT;
            break;
        }
        ret = (policy == 0) ? 0 : -EPERM;
        break;
    }
    case SYS_sched_getattr: {
        /* Пишем sched_attr версии 0 (48 Б) + поля версии 1 (56 Б), SCHED_OTHER. */
        uint8_t attr[56];
        uint32_t size = 56;
        if (!p || ((uint32_t)a1 != 0 && (uint32_t)a1 != (uint32_t)p->pid)) {
            ret = -ESRCH;
            break;
        }
        if ((uint32_t)a3 < 48) {
            ret = -EINVAL;
            break;
        }
        memset(attr, 0, sizeof(attr));
        memcpy(attr + 0, &size, 4);
        uint64_t n = (uint64_t)(uint32_t)a3 < sizeof(attr) ? (uint64_t)(uint32_t)a3 : sizeof(attr);
        ret = sys_copy_to_user(p, (void *)(uintptr_t)a2, attr, (size_t)n) ? -EFAULT : 0;
        break;
    }
    case SYS_ioprio_get:
        /* IOPRIO_WHO_PROCESS=1, PGRP=2, USER=3. Класс по умолчанию IOPRIO_CLASS_NONE = 0. */
        if ((int)a1 < 1 || (int)a1 > 3)
            ret = -EINVAL;
        else if (!p || ((int)a1 == 1 && (uint32_t)a2 != 0 && (uint32_t)a2 != (uint32_t)p->pid))
            ret = -ESRCH;
        else
            ret = 0;
        break;
    case SYS_ioprio_set: {
        /* Класс: 0 NONE, 1 RT (только root), 2 BE, 3 IDLE. Значение не ведётся. */
        int cls = (int)((uint32_t)a3 >> 13);
        if ((int)a1 < 1 || (int)a1 > 3) {
            ret = -EINVAL;
            break;
        }
        if (!p || ((int)a1 == 1 && (uint32_t)a2 != 0 && (uint32_t)a2 != (uint32_t)p->pid)) {
            ret = -ESRCH;
            break;
        }
        if (cls < 0 || cls > 3) {
            ret = -EINVAL;
            break;
        }
        ret = (cls == 1 && p->cred.euid != 0) ? -EPERM : 0;
        break;
    }
    case SYS_restart_syscall:
        ret = -EINTR;
        break;
    case SYS_swapon:
    case SYS_swapoff:
        /* Подкачки нет: не root -> EPERM, root -> EINVAL (раздел не найден). */
        ret = (!p || p->cred.euid != 0) ? -EPERM : -EINVAL;
        break;
    case SYS_adjtimex:
    case SYS_clock_adjtime: {
        /* struct timex (208 Б). Параметры NTP не применяются; возвращаем состояние часов:
           TIME_OK (0), время из RTC. Изменение режимов - только root. */
        uint8_t tx[208];
        uint32_t modes;
        uint64_t addr = (nr == SYS_adjtimex) ? a1 : a2;
        int64_t sec_us[2];
        if (!p) {
            ret = -EPERM;
            break;
        }
        if (nr == SYS_clock_adjtime && (int)a1 != 0) { /* только CLOCK_REALTIME */
            ret = -EINVAL;
            break;
        }
        if (!addr || sys_copy_from_user(p, tx, (const void *)(uintptr_t)addr, sizeof(tx)) != 0) {
            ret = -EFAULT;
            break;
        }
        memcpy(&modes, tx, 4);
        if (modes != 0 && p->cred.euid != 0) {
            ret = -EPERM;
            break;
        }
        {
            uint64_t now = sys_realtime_ns();
            sec_us[0] = (int64_t)(now / 1000000000ULL);
            sec_us[1] = (int64_t)((now % 1000000000ULL) / 1000ULL);
        }
        memset(tx, 0, sizeof(tx));
        memcpy(tx + 72, sec_us, 16); /* time: struct timeval */
        ret = sys_copy_to_user(p, (void *)(uintptr_t)addr, tx, sizeof(tx)) ? -EFAULT : 0;
        break;
    }
    case SYS_clock_settime: {
        int64_t ts[2];
        if (!p || p->cred.euid != 0) {
            ret = -EPERM;
            break;
        }
        if ((int)a1 != 0) { /* только CLOCK_REALTIME */
            ret = -EINVAL;
            break;
        }
        if (sys_copy_from_user(p, ts, (const void *)(uintptr_t)a2, sizeof(ts)) != 0) {
            ret = -EFAULT;
            break;
        }
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL) {
            ret = -EINVAL;
            break;
        }
        time_set_realtime_epoch(ts[0]);
        ret = 0;
        break;
    }
    case SYS_sethostname:
    case SYS_setdomainname: {
        char *dst = (nr == SYS_sethostname) ? g_hostname : g_domainname;
        char tmp[65];
        if (!p || p->cred.euid != 0) {
            ret = -EPERM;
            break;
        }
        if (a2 > 64) {
            ret = -EINVAL;
            break;
        }
        if (a2 && sys_copy_from_user(p, tmp, (const void *)(uintptr_t)a1, (size_t)a2) != 0) {
            ret = -EFAULT;
            break;
        }
        memset(dst, 0, 65);
        if (a2)
            memcpy(dst, tmp, (size_t)a2);
        ret = 0;
        break;
    }
    case SYS_reboot: {
        /* LINUX_REBOOT_MAGIC1 = 0xfee1dead; magic2 - один из допустимых. Только root. */
        uint32_t m1 = (uint32_t)a1, m2 = (uint32_t)a2, cmd = (uint32_t)a3;
        uacpi_status st;
        if (!p || p->cred.euid != 0) {
            ret = -EPERM;
            break;
        }
        if (m1 != 0xfee1deadu ||
            (m2 != 672274793u && m2 != 85072278u && m2 != 369367448u && m2 != 537993216u)) {
            ret = -EINVAL;
            break;
        }
        if (cmd == 0x01234567u || cmd == 0xA1B2C3D4u) { /* RESTART, RESTART2 */
            st = uacpi_reboot();
            ret = (st == UACPI_STATUS_OK) ? 0 : -EIO;
            break;
        }
        if (cmd == 0x4321FEDCu) { /* POWER_OFF */
            st = uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5);
            if (st != UACPI_STATUS_OK) {
                ret = -EIO;
                break;
            }
            __asm__ volatile("cli");
            st = uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S5);
            ret = -EIO; /* при успехе сюда не возвращаемся */
            break;
        }
        if (cmd == 0xCDEF0123u) { /* HALT */
            __asm__ volatile("cli");
            for (;;)
                __asm__ volatile("hlt");
        }
        if (cmd == 0x89ABCDEFu || cmd == 0) { /* CAD_ON / CAD_OFF: Ctrl+Alt+Del не ведётся */
            ret = 0;
            break;
        }
        ret = -EINVAL;
        break;
    }
    case SYS_setxattr:
    case SYS_getxattr:
    case SYS_listxattr:
    case SYS_removexattr:
        ret = xattr_path_check(p, a1, 1);
        break;
    case SYS_lsetxattr:
    case SYS_lgetxattr:
    case SYS_llistxattr:
    case SYS_lremovexattr:
        ret = xattr_path_check(p, a1, 0);
        break;
    case SYS_fsetxattr:
    case SYS_fgetxattr:
    case SYS_flistxattr:
    case SYS_fremovexattr:
        ret = xattr_fd_check(p, a1);
        break;
    case SYS_mq_open:
        ret = sys_mq_open(p, a1, a2, a3, a4);
        break;
    case SYS_mq_unlink:
        ret = sys_mq_unlink(p, a1);
        break;
    case SYS_mq_timedsend:
        ret = sys_mq_timedsend(p, a1, a2, a3, a4, a5);
        break;
    case SYS_mq_timedreceive:
        ret = sys_mq_timedreceive(p, a1, a2, a3, a4, a5);
        break;
    case SYS_mq_notify:
        ret = sys_mq_notify(p, a1, a2);
        break;
    case SYS_mq_getsetattr:
        ret = sys_mq_getsetattr(p, a1, a2, a3);
        break;
    case SYS_ustat:
        ret = sys_ustat(p, a1, a2);
        break;
    case SYS_sysfs:
        ret = sys_sysfs(p, a1, a2, a3);
        break;
    case SYS_acct:
        ret = sys_acct(p, a1);
        break;
    case SYS_quotactl:
        ret = sys_quotactl(p, a1, a2, a3, a4);
        break;
    case SYS_set_mempolicy:
        ret = sys_set_mempolicy(p, a1, a2, a3);
        break;
    case SYS_msgget:
    case SYS_msgsnd:
    case SYS_msgrcv:
    case SYS_msgctl:
    case SYS_semget:
    case SYS_semop:
    case SYS_semctl:
    case SYS_semtimedop:
        ret = sys_sysv_ipc(p, nr, a1, a2, a3, a4, a5);
        break;
    case SYS_utime:
    case SYS_utimes:
        ret = p ? sys_at_common(p, nr, a1, a2, a3, a4, a5, a6) : -EFAULT;
        break;
    case SYS_clock_getres: {
        /* struct timespec {0, 1}: разрешение 1 нс. Поддержанные clockid: 0..7. */
        int64_t ts[2] = {0, 1};
        if ((int)a1 < 0 || (int)a1 > 7) {
            ret = -EINVAL;
            break;
        }
        ret = 0;
        if (a2 && sys_copy_to_user(p, (void *)(uintptr_t)a2, ts, sizeof(ts)) != 0)
            ret = -EFAULT;
        break;
    }
    case SYS_getgroups:
        /* Дополнительные группы не ведутся: список пуст. */
        ret = (int64_t)a1 < 0 ? -EINVAL : 0;
        break;
    case SYS_setgroups:
        if (!p || p->cred.euid != 0) {
            ret = -EPERM;
            break;
        }
        ret = (a1 > 65536) ? -EINVAL : 0;
        break;
    case SYS_setreuid:
    case SYS_setregid: {
        /* -1 = не менять. Без root новые значения должны совпадать с real/effective. */
        int is_uid = (nr == SYS_setreuid);
        int32_t rv = (int32_t)a1;
        int32_t ev = (int32_t)a2;
        uint32_t r_old, e_old;
        if (!p) {
            ret = -EPERM;
            break;
        }
        r_old = is_uid ? (uint32_t)p->cred.uid : (uint32_t)p->cred.gid;
        e_old = is_uid ? (uint32_t)p->cred.euid : (uint32_t)p->cred.egid;
        if (p->cred.euid != 0) {
            if ((rv != -1 && (uint32_t)rv != r_old && (uint32_t)rv != e_old) ||
                (ev != -1 && (uint32_t)ev != r_old && (uint32_t)ev != e_old)) {
                ret = -EPERM;
                break;
            }
        }
        if (rv != -1) {
            if (is_uid) p->cred.uid = (vfs_uid_t)rv;
            else        p->cred.gid = (vfs_gid_t)rv;
        }
        if (ev != -1) {
            if (is_uid) p->cred.euid = (vfs_uid_t)ev;
            else        p->cred.egid = (vfs_gid_t)ev;
        }
        ret = 0;
        break;
    }
    case SYS_getpriority:
    case SYS_setpriority: {
        /* PRIO_PROCESS=0, PRIO_PGRP=1, PRIO_USER=2. nice не хранится: всегда 0 (возврат 20). */
        int which = (int)a1;
        uint32_t who = (uint32_t)a2;
        if (!p) {
            ret = -ESRCH;
            break;
        }
        if (which < 0 || which > 2) {
            ret = -EINVAL;
            break;
        }
        if (which == 0 && who != 0 && who != (uint32_t)p->pid) {
            ret = -ESRCH;
            break;
        }
        if (nr == SYS_getpriority) {
            ret = 20;
            break;
        }
        if ((int32_t)a3 < 0 && p->cred.euid != 0) {
            ret = -EACCES;
            break;
        }
        ret = 0;
        break;
    }
    case SYS_socket:
        ret = p ? sys_socket(p, a1, a2, a3) : -EBADF;
        break;
    case SYS_connect:
        ret = p ? sys_connect(p, a1, a2, a3) : -EBADF;
        break;
    case SYS_accept:
        ret = p ? sys_accept_sock(p, a1, a2, a3, 0) : -EBADF;
        break;
    case SYS_accept4:
        ret = p ? sys_accept_sock(p, a1, a2, a3, a4) : -EBADF;
        break;
    case SYS_sendto:
        ret = p ? sys_sendto(p, a1, a2, a3, a4, a5, a6) : -EBADF;
        break;
    case SYS_recvfrom:
        ret = p ? sys_recvfrom(p, a1, a2, a3, a4, a5, a6) : -EBADF;
        break;
    case SYS_sendmsg:
        ret = p ? sys_sendmsg(p, a1, a2, a3) : -EBADF;
        break;
    case SYS_recvmsg:
        ret = p ? sys_recvmsg(p, a1, a2, a3) : -EBADF;
        break;
    case SYS_sendmmsg:
        ret = p ? sys_sendmmsg(p, a1, a2, a3, a4) : -EBADF;
        break;
    case SYS_recvmmsg:
        ret = p ? sys_recvmmsg(p, a1, a2, a3, a4, a5) : -EBADF;
        break;
    case SYS_shutdown:
        ret = p ? sys_shutdown_sock(p, a1, a2) : -EBADF;
        break;
    case SYS_bind:
        ret = p ? sys_bind(p, a1, a2, a3) : -EBADF;
        break;
    case SYS_listen:
        ret = p ? sys_listen_sock(p, a1, a2) : -EBADF;
        break;
    case SYS_getsockname:
        ret = p ? sys_getsockname(p, a1, a2, a3, false) : -EBADF;
        break;
    case SYS_getpeername:
        ret = p ? sys_getsockname(p, a1, a2, a3, true) : -EBADF;
        break;
    case SYS_socketpair:
        ret = p ? sys_socketpair(p, a1, a2, a3, a4) : -EBADF;
        break;
    case SYS_setsockopt:
        ret = p ? sys_setsockopt(p, a1, a2, a3, a4, a5) : -EBADF;
        break;
    case SYS_getsockopt:
        ret = p ? sys_getsockopt(p, a1, a2, a3, a4, a5) : -EBADF;
        break;
    case SYS_clone:
        ret = p ? sys_clone(p, cur, regs, a1, a2, a3, a4, a5) : -ENOMEM;
        break;
    case SYS_vfork:
        ret = p ? sys_fork(p, regs) : -ENOMEM;
        break;
    case SYS_clone3:
        ret = p ? sys_clone3(p, cur, regs, a1, a2) : -ENOMEM;
        break;
    case SYS_futex:
        ret = p ? sys_futex(p, cur, a1, a2, a3, a4, a5, a6) : -EFAULT;
        break;
    case SYS_epoll_create:
        ret = p ? sys_epoll_create(p, 0) : -ENOMEM;
        break;
    case SYS_epoll_create1:
        ret = p ? sys_epoll_create(p, a1) : -ENOMEM;
        break;
    case SYS_epoll_ctl:
        ret = p ? sys_epoll_ctl(p, a1, a2, a3, a4) : -EBADF;
        break;
    case SYS_epoll_wait:
        ret = p ? sys_epoll_wait(p, a1, a2, a3, (int64_t)a4, 0) : -EBADF;
        break;
    case SYS_epoll_pwait:
        ret = p ? sys_epoll_wait(p, a1, a2, a3, (int64_t)a4, a5) : -EBADF;
        break;
    case SYS_memfd_create:
        ret = p ? sys_memfd_create(p, a1, a2) : -EFAULT;
        break;
    case SYS_poll:
        ret = p ? sys_poll(p, a1, a2, (int64_t)a3) : -EFAULT;
        break;
    case SYS_ppoll:
        ret = p ? sys_ppoll(p, a1, a2, a3, a4, a5) : -EFAULT;
        break;
    case SYS_select:
        ret = p ? sys_select(p, a1, a2, a3, a4, a5) : -EFAULT;
        break;
    case SYS_pselect6:
        ret = p ? sys_pselect6(p, a1, a2, a3, a4, a5, a6) : -EFAULT;
        break;
    case SYS_openat:
        ret = p ? sys_openat(p, a1, a2, a3, a4) : -EBADF;
        break;
    case SYS_newfstatat: {
        /* dirfd учитывается для относительных путей (resolve_at). */
        ret = p ? sys_newfstatat(p, a1, a2, a3, a4) : -EBADF;
        break;
    }
    case SYS_readv:
        ret = p ? sys_readv(p, a1, a2, a3, 0, -1) : -EBADF;
        break;
    case SYS_writev:
        ret = p ? sys_readv(p, a1, a2, a3, 1, -1) : -EBADF;
        break;
    case SYS_pread64:
        ret = p ? sys_readv(p, a1, a2, a3, 0, (int64_t)a4) : -EBADF;
        break;
    case SYS_pwrite64:
        ret = p ? sys_readv(p, a1, a2, a3, 1, (int64_t)a4) : -EBADF;
        break;
    case SYS_getrandom:
        ret = p ? sys_getrandom(p, a1, a2, a3) : -EFAULT;
        break;
    case SYS_prlimit64:
        /* prlimit64(pid, resource, new, old) */
        ret = p ? rlimit_op(p, a1, a2, a3, a4) : -ESRCH;
        break;
    case SYS_getrlimit:
        ret = p ? rlimit_op(p, 0, a1, 0, a2) : -ESRCH;
        break;
    case SYS_setrlimit:
        ret = p ? rlimit_op(p, 0, a1, a2, 0) : -ESRCH;
        break;
    case SYS_set_tid_address:
        if (cur) {
            cur->clear_tid_addr = a1;
            ret = (int64_t)cur->tid;
        } else {
            ret = -ESRCH;
        }
        break;
    case SYS_madvise:
        ret = process_madvise(p, a1, a2, (int)a3);
        break;
    case SYS_mremap:
        ret = (int64_t)process_mremap(p, a1, a2, a3, a4, a5);
        break;
    case SYS_mincore:
        ret = sys_mincore(p, a1, a2, a3);
        break;
    case SYS_flock:
        ret = sys_flock(p, a1, a2);
        break;
    case SYS_faccessat:
    case SYS_fchmodat:
    case SYS_fchownat:
    case SYS_futimesat:
    case SYS_linkat:
    case SYS_mkdirat:
    case SYS_mknodat:
    case SYS_readlinkat:
    case SYS_renameat:
    case SYS_renameat2:
    case SYS_symlinkat:
    case SYS_unlinkat:
    case SYS_utimensat:
        ret = sys_at_common(p, nr, a1, a2, a3, a4, a5, a6);
        break;
    case SYS_statx:
        ret = sys_statx(p, a1, a2, a3, a4, a5);
        break;
    case SYS_timerfd_create:
        ret = sys_timerfd_create(p, a1, a2);
        break;
    case SYS_timerfd_settime:
        ret = sys_timerfd_settime(p, a1, a2, a3, a4);
        break;
    case SYS_timerfd_gettime:
        ret = sys_timerfd_gettime(p, a1, a2);
        break;
    case SYS_eventfd2:
    case SYS_eventfd:
        ret = sys_eventfd2(p, a1, a2);
        break;
    case SYS_signalfd4:
        ret = sys_signalfd4(p, a1, a2, a3, a4);
        break;
    case SYS_signalfd:
        ret = sys_signalfd4(p, a1, a2, a3, 0);
        break;
    case SYS_inotify_init1:
        ret = sys_inotify_init1(p, a1);
        break;
    case SYS_inotify_init:
        ret = sys_inotify_init1(p, 0);
        break;
    case SYS_inotify_add_watch:
        ret = sys_inotify_add_watch(p, a1, a2, a3);
        break;
    case SYS_inotify_rm_watch:
        ret = sys_inotify_rm_watch(p, a1, a2);
        break;
    case SYS_pidfd_open:
        ret = sys_pidfd_open(p, a1, a2);
        break;
    case SYS_pidfd_send_signal:
        ret = sys_pidfd_send_signal(p, a1, a2, a3, a4);
        break;
    case SYS_sendfile:
        ret = sys_sendfile(p, a1, a2, a3, a4);
        break;
    case SYS_splice:
        ret = sys_splice(p, a1, a2, a3, a4, a5, a6);
        break;
    case SYS_tee:
        ret = sys_tee(p, a1, a2, a3, a4);
        break;
    case SYS_vmsplice:
        ret = sys_vmsplice(p, a1, a2, a3, a4);
        break;
    case SYS_copy_file_range:
        ret = sys_copy_file_range(p, a1, a2, a3, a4, a5, a6);
        break;
    case SYS_fallocate:
        ret = sys_fallocate(p, a1, a2, a3, a4);
        break;
    case SYS_statfs:
        ret = sys_statfs_common(p, a1, a2, 0, 0);
        break;
    case SYS_fstatfs:
        ret = sys_statfs_common(p, 0, a2, 1, a1);
        break;
    case SYS_syncfs: {
        struct open_file_desc *ofd = process_fd_get(p, (int)a1);
        ret = ofd ? vfs_sync() : -EBADF;
        break;
    }
    case SYS_timer_create:
    case SYS_timer_settime:
    case SYS_timer_gettime:
    case SYS_timer_getoverrun:
    case SYS_timer_delete:
        ret = sys_posix_timer(p, nr, a1, a2, a3, a4);
        break;
    case SYS_getitimer:
    case SYS_setitimer:
    case SYS_alarm:
        ret = sys_itimer(p, nr, a1, a2, a3);
        break;
    case SYS_clock_nanosleep:
        ret = sys_clock_nanosleep(p, a1, a2, a3, a4);
        break;
    case SYS_prctl:
        ret = sys_prctl(p, cur, a1, a2, a3, a4, a5);
        break;
    case SYS_ptrace:
        ret = sys_ptrace(p, cur, a1, a2, a3, a4);
        break;
    case SYS_seccomp:
        ret = sys_seccomp(p, a1, a2, a3);
        break;
    case SYS_mount:
    case SYS_umount2:
    case SYS_pivot_root:
    case SYS_chroot:
        ret = sys_mount_family(p, nr, a1, a2, a3, a4, a5);
        break;
    case SYS_unshare:
        ret = sys_unshare(p, a1);
        break;
    case SYS_setns:
        ret = sys_setns(p, a1, a2);
        break;
    case SYS_sched_setaffinity:
    case SYS_sched_getaffinity:
        ret = sys_sched_affinity(p, cur, nr, a1, a2, a3);
        break;
    case SYS_getcpu:
        ret = sys_getcpu(p, a1, a2, a3);
        break;
    case SYS_rseq:
        ret = sys_rseq(p, cur, a1, a2, a3, a4);
        break;
    case SYS_set_robust_list:
        ret = sys_set_robust_list(p, cur, a1, a2);
        break;
    case SYS_get_robust_list:
        ret = sys_get_robust_list(p, cur, a1, a2, a3);
        break;
    case SYS_personality:
        ret = sys_personality(p, a1);
        break;
    case SYS_mlock:
    case SYS_munlock:
    case SYS_mlockall:
    case SYS_munlockall:
    case SYS_mlock2:
    case SYS_mbind:
        ret = sys_mlock_family(p, nr, a1, a2, a3);
        break;
    case SYS_get_mempolicy:
        ret = sys_get_mempolicy(p, a1, a2, a3, a4, a5);
        break;
    case SYS_futex_waitv:
        ret = sys_futex_waitv(p, cur, a1, a2, a3, a4, a5);
        break;
    case SYS_epoll_pwait2:
        ret = sys_epoll_pwait2(p, a1, a2, a3, a4, a5);
        break;
    case SYS_io_uring_setup:
        ret = sys_io_uring_setup(p, a1, a2);
        break;
    case SYS_io_uring_enter:
        ret = sys_io_uring_enter(p, a1, a2, a3, a4, a5);
        break;
    case SYS_io_uring_register:
        ret = sys_io_uring_register(p, a1, a2, a3, a4);
        break;
    case SYS_io_setup:
        ret = sys_io_setup(p, a1, a2);
        break;
    case SYS_io_destroy:
        ret = sys_io_destroy(p, a1);
        break;
    case SYS_io_submit:
        ret = sys_io_submit(p, a1, a2, a3);
        break;
    case SYS_io_getevents:
        ret = sys_io_getevents(p, a1, a2, a3, a4, a5);
        break;
    case SYS_io_cancel:
        ret = sys_io_cancel(p, a1, a2, a3);
        break;
    default:
        ret = -ENOSYS;
        break;
    }
    process_apply_creds(NULL);
    if (p && regs && nr != SYS_exit && nr != SYS_exit_group)
        signal_deliver_syscall_exit(p, cur, regs, ret, nr);
    if (p && regs && nr != SYS_exit && nr != SYS_exit_group)
        ptrace_syscall_stop_hook(p, cur, regs, false, ret);
    return ret;
}
