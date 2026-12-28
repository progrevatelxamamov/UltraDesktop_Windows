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

extern void syscall_entry_asm(void);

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
    if (!path || !path[0])
        return -ENOENT;
    if (path[0] == '/') {
        size_t n = strlen(path);
        if (n >= cap)
            return -ENAMETOOLONG;
        memcpy(out, path, n + 1);
        return 0;
    }
    const char *cwd = (p && p->cwd[0]) ? p->cwd : "/";
    size_t clen = strlen(cwd);
    size_t plen = strlen(path);
    if (clen + 1 + plen >= cap)
        return -ENAMETOOLONG;
    memcpy(out, cwd, clen);
    size_t o = clen;
    if (o == 0 || out[o - 1] != '/')
        out[o++] = '/';
    memcpy(out + o, path, plen);
    out[o + plen] = 0;
    return 0;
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
    if (ofd->kind == OFD_KIND_PIPE)
        return (int)pipe_read_ofd(ofd, buf, count,
                                  (ofd->flags & O_NONBLOCK) != 0);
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
    if (ofd->kind == OFD_KIND_PIPE)
        return (int)pipe_write_ofd(ofd, buf, count,
                                   (ofd->flags & O_NONBLOCK) != 0);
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
    } else if (ofd->kind == OFD_KIND_SOCKET) {
        st.mode = S_IFSOCK | 0777;
        st.nlink = 1;
    } else if (ofd->kind == OFD_KIND_PIPE) {
        st.mode = S_IFIFO | 0600;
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
        ofd->kind == OFD_KIND_PIPE)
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
            if (ofd && (ofd->flags & OFD_CLOEXEC))
                process_fd_close(p, i);
        }
    }
    cur->fs_base = fs_base;
    wrmsr(MSR_FS_BASE, fs_base);
    if (p->pml4_phys)
        write_cr3(p->pml4_phys);
    regs->user_rip = entry;
    regs->rcx = entry;
    regs->user_rsp = rsp;
    regs->r11 = 0x202;
    return 0;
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
};

static int getdents_cb(void *ctxp, const char *name, unsigned int name_len,
                       vfs_ino_t ino, uint32_t type, uint64_t pos)
{
    struct getdents_ctx *ctx = (struct getdents_ctx *)ctxp;
    (void)pos;
    uint64_t reclen = (19 + name_len + 1 + 7) & ~7ULL;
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
    memcpy(tmp, &hdr, 19);
    memcpy(tmp + 19, name, name_len);
    int r = sys_copy_to_user(ctx->p, (void *)(uintptr_t)at, tmp, reclen);
    free(tmp);
    if (r != 0)
        return 1;
    ctx->written += reclen;
    return 0;
}

static int sys_getdents64(struct process *p, struct open_file_desc *ofd,
                          uint64_t buf_addr, uint64_t count)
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

int64_t syscall_dispatch(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5, uint64_t a6,
                         struct syscall_regs *regs)
{
    (void)a5;
    (void)a6;
    thread_t *cur = sched_get_current();
    struct process *p = cur ? cur->process : NULL;
    process_apply_creds(p);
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
            int code = 0;
            uint64_t cpid = 0;
            int r = process_child_wait(p, (uint64_t)(int64_t)a1, &code, &cpid);
            if (r < 0) {
                ret = r;
                break;
            }
            if (r == 1) {
                if (a2) {
                    int status = (code & 0xff) << 8;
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
            yield_cpu();
        }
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
        uint64_t now = sched_get_time_ns();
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
        uint64_t now = sched_get_time_ns();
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
            sched_sleep_ms(ms);
            if (a2)
                sys_copy_to_user(p, (void *)(uintptr_t)a2, &rem, sizeof(rem));
            ret = 0;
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
            ret = (ofd->flags & OFD_CLOEXEC) ? 1 : 0;
        } else if (cmd == 2) { /* F_SETFD */
            if (a3 & 1)
                ofd->flags |= OFD_CLOEXEC;
            else
                ofd->flags &= ~OFD_CLOEXEC;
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
                ofd->flags |= OFD_CLOEXEC; /* dup разделяет OFD: бит общий */
            ret = nfd;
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
        else
            ret = -EINVAL; /* VFS: нет fd-truncate в нашем слое */
        break;
    }
    case SYS_sync:
        vfs_sync();
        ret = 0;
        break;
    case SYS_kill:
        ret = (p && ((uint64_t)(int64_t)a1 == p->pid || a1 == 0)) ? 0 : -EPERM;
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
            cur->gs_base = a2;
            __asm__ volatile("swapgs");
            wrmsr(MSR_GS_BASE, a2);
            __asm__ volatile("swapgs");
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
        ret = ofd ? sys_getdents64(p, ofd, a2, a3) : -EBADF;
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
        memcpy(uts + 2 * 65, "0.1", 3);
        memcpy(uts + 4 * 65, "x86_64", 6);
        ret = sys_copy_to_user(p, (void *)(uintptr_t)a1, uts, sizeof(uts));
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
        ret = p ? sys_select(p, a1, a2, a3, a4, a5) : -EFAULT;
        break;
    case SYS_openat:
        ret = p ? sys_openat(p, a1, a2, a3, a4) : -EBADF;
        break;
    case SYS_newfstatat: {
        /* dirfd относительных путей не поддержан: только AT_FDCWD/-абсолют. */
        if (!p) {
            ret = -EBADF;
            break;
        }
        char upath[256];
        int r = sys_strncpy_from_user(p, upath,
                                      (const char *)(uintptr_t)a2,
                                      sizeof(upath));
        if (r < 0) {
            ret = r;
            break;
        }
        if (upath[0] != '/' &&
            (int64_t)a1 != -100 /* AT_FDCWD */ &&
            process_fd_get(p, (int)a1) == NULL) {
            ret = -EBADF;
            break;
        }
        ret = sys_stat_path(p, (uint64_t)a2, a3, !(a4 & 0x100 /*AT_SYMLINK_NOFOLLOW*/));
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
    case SYS_prlimit64: {
        /* 자원: 0=CPU..9=STACK. Отдаём щедрые/осмысленные пределы. */
        if (!p) {
            ret = -ESRCH;
            break;
        }
        uint64_t lim[2] = {0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL};
        if (a4 == 7) /* RLIMIT_STACK */
            lim[0] = lim[1] = 8ull << 20;
        ret = 0;
        if (a3) {
            int cr = sys_copy_to_user(p, (void *)(uintptr_t)a3, lim, 16);
            if (cr != 0)
                ret = cr;
        }
        break;
    }
    case SYS_set_tid_address:
        if (cur) {
            cur->clear_tid_addr = a1;
            ret = (int64_t)cur->tid;
        } else {
            ret = -ESRCH;
        }
        break;
    default:
        ret = -ENOSYS;
        break;
    }
    process_apply_creds(NULL);
    return ret;
}
