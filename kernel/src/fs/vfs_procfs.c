/* procfs: /proc только для чтения.
 *
 * Содержимое генерируется при open() и живёт в f_private до close().
 * Ключ inode (i_private) кодирует (pid << 8) | тип. pid = 0 для файлов корня.
 *
 * Сейчас: version, uptime, meminfo, cpuinfo, mounts, filesystems, self,
 * и каталоги <pid>/ с stat, status, cmdline, exe.
 *
 * Ограничения (честно):
 *  - uptime: второе поле (idle) всегда 0.00, время простоя не ведётся;
 *  - meminfo: Buffers/Cached/Swap* = 0, кэш страниц не учитывается;
 *  - <pid>/stat: state всегда S, starttime/vsize/rss = 0, utime = суммарное CPU;
 *  - <pid>/cmdline: только путь исполняемого файла (argv не сохраняется);
 *  - loadavg не реализован (нет подсчёта средней нагрузки).
 */

#include <fs/vfs.h>
#include <process/process.h>
#include <scheduler/scheduler.h>
#include <services/globaltimeservice.h>
#include <services/hal_apic.h>
#include <mm/pmm.h>
#include <mm/malloc.h>
#include <stdio.h>
#include <stdarg.h>
#include <stb.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <stddef.h>

#define S_IFMT_X 0170000

#define PROC_T_ROOT        0
#define PROC_T_PIDDIR     1
#define PROC_T_VERSION    2
#define PROC_T_UPTIME     3
#define PROC_T_MEMINFO    4
#define PROC_T_CPUINFO    5
#define PROC_T_MOUNTS     6
#define PROC_T_FILESYSTEMS 7
#define PROC_T_SELF       8
#define PROC_T_STAT       9
#define PROC_T_STATUS     10
#define PROC_T_CMDLINE    11
#define PROC_T_EXE        12

#define PROC_KEY(pid, type) ((uintptr_t)(((uint64_t)(pid) << 8) | (uint64_t)(type)))
#define PROC_KEY_TYPE(key)  ((int)((uintptr_t)(key) & 0xFF))
#define PROC_KEY_PID(key)   ((uint64_t)((uintptr_t)(key) >> 8))

struct proc_entry {
    const char *name;
    int type;
    vfs_mode_t mode;
};

static const struct proc_entry s_root_entries[] = {
    { "version", PROC_T_VERSION, S_IFREG | 0444 },
    { "uptime", PROC_T_UPTIME, S_IFREG | 0444 },
    { "meminfo", PROC_T_MEMINFO, S_IFREG | 0444 },
    { "cpuinfo", PROC_T_CPUINFO, S_IFREG | 0444 },
    { "mounts", PROC_T_MOUNTS, S_IFREG | 0444 },
    { "filesystems", PROC_T_FILESYSTEMS, S_IFREG | 0444 },
    { "self", PROC_T_SELF, S_IFLNK | 0777 },
};

static const struct proc_entry s_pid_entries[] = {
    { "stat", PROC_T_STAT, S_IFREG | 0444 },
    { "status", PROC_T_STATUS, S_IFREG | 0444 },
    { "cmdline", PROC_T_CMDLINE, S_IFREG | 0444 },
    { "exe", PROC_T_EXE, S_IFLNK | 0777 },
};

#define ROOT_COUNT ((int)(sizeof(s_root_entries) / sizeof(s_root_entries[0])))
#define PID_COUNT  ((int)(sizeof(s_pid_entries) / sizeof(s_pid_entries[0])))

struct proc_snap {
    char *buf;
    size_t len;
    size_t cap;
};

static struct inode_operations proc_inode_ops;
static struct file_operations proc_dir_ops;
static struct file_operations proc_file_ops;

static vfs_ino_t proc_ino(uintptr_t key)
{
    return (vfs_ino_t)(key + 16);
}

static struct vfs_inode *proc_make_inode(struct vfs_super *sb, uintptr_t key, vfs_mode_t mode)
{
    struct vfs_inode *inode = vfs_alloc_inode(sb);
    if (!inode)
        return NULL;
    inode->ino = proc_ino(key);
    inode->mode = mode;
    inode->uid = 0;
    inode->gid = 0;
    inode->size = 0;
    inode->nlink = (mode & S_IFMT_X) == S_IFDIR ? 2 : 1;
    inode->i_op = &proc_inode_ops;
    if ((mode & S_IFMT_X) == S_IFDIR)
        inode->i_fop = &proc_dir_ops;
    else if ((mode & S_IFMT_X) == S_IFREG)
        inode->i_fop = &proc_file_ops;
    else
        inode->i_fop = NULL;
    inode->i_private = (void *)key;
    return inode;
}

static int proc_parse_pid(const char *name, uint64_t *out)
{
    uint64_t v = 0;
    if (!name[0])
        return 0;
    for (const char *c = name; *c; c++) {
        if (*c < '0' || *c > '9')
            return 0;
        v = v * 10 + (uint64_t)(*c - '0');
    }
    if (name[0] == '0' && name[1] != 0)
        return 0;
    *out = v;
    return 1;
}

static int proc_lookup(struct vfs_inode *dir, struct vfs_dentry *dentry)
{
    int type = PROC_KEY_TYPE(dir->i_private);
    uint64_t pid = PROC_KEY_PID(dir->i_private);
    const char *name = dentry->d_name;

    if (type == PROC_T_ROOT) {
        for (int i = 0; i < ROOT_COUNT; i++) {
            if (strcmp(name, s_root_entries[i].name) == 0) {
                dentry->d_inode = proc_make_inode(dir->sb,
                                                  PROC_KEY(0, s_root_entries[i].type),
                                                  s_root_entries[i].mode);
                return dentry->d_inode ? 0 : -ENOMEM;
            }
        }
        {
            uint64_t want;
            struct process *p;
            if (!proc_parse_pid(name, &want))
                return -ENOENT;
            p = process_by_pid(want);
            if (!p)
                return -ENOENT;
            dentry->d_inode = proc_make_inode(dir->sb, PROC_KEY(want, PROC_T_PIDDIR),
                                              S_IFDIR | 0555);
            return dentry->d_inode ? 0 : -ENOMEM;
        }
    }
    if (type == PROC_T_PIDDIR) {
        if (!process_by_pid(pid))
            return -ENOENT;
        for (int i = 0; i < PID_COUNT; i++) {
            if (strcmp(name, s_pid_entries[i].name) == 0) {
                dentry->d_inode = proc_make_inode(dir->sb,
                                                  PROC_KEY(pid, s_pid_entries[i].type),
                                                  s_pid_entries[i].mode);
                return dentry->d_inode ? 0 : -ENOMEM;
            }
        }
    }
    return -ENOENT;
}

/* ---------- генераторы содержимого ---------- */

static void snap_append(struct proc_snap *s, const char *txt)
{
    size_t n = strlen(txt);
    if (s->len + n + 1 > s->cap) {
        size_t nc = s->cap ? s->cap : 256;
        char *nb;
        while (s->len + n + 1 > nc)
            nc *= 2;
        nb = (char *)realloc(s->buf, nc);
        if (!nb)
            return;
        s->buf = nb;
        s->cap = nc;
    }
    memcpy(s->buf + s->len, txt, n);
    s->len += n;
    s->buf[s->len] = 0;
}

static void snap_printf(struct proc_snap *s, const char *fmt, ...)
{
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    stbsp_vsnprintf(line, (int)sizeof(line), fmt, ap);
    va_end(ap);
    snap_append(s, line);
}

static void gen_version(struct proc_snap *s)
{
    snap_append(s, "UltraDesktop version x86_64\n");
}

static void gen_uptime(struct proc_snap *s)
{
    uint64_t ms = time_get_uptime_ms();
    snap_printf(s, "%llu.%02llu 0.00\n", (unsigned long long)(ms / 1000),
                (unsigned long long)((ms % 1000) / 10));
}

static void gen_meminfo(struct proc_snap *s)
{
    unsigned long long total = (unsigned long long)pmm_total_pages() * 4;
    unsigned long long freek = (unsigned long long)pmm_free_pages_count() * 4;
    snap_printf(s, "MemTotal:       %llu kB\n", total);
    snap_printf(s, "MemFree:        %llu kB\n", freek);
    snap_printf(s, "MemAvailable:   %llu kB\n", freek);
    snap_append(s, "Buffers:               0 kB\n");
    snap_append(s, "Cached:                0 kB\n");
    snap_append(s, "SwapTotal:             0 kB\n");
    snap_append(s, "SwapFree:              0 kB\n");
}

static void cpuid_str(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}

static void gen_cpuinfo(struct proc_snap *s)
{
    char brand[49];
    uint32_t a, b, c, d;
    uint32_t *w = (uint32_t *)brand;
    unsigned ncpu = (unsigned)g_lapic_count;
    if (ncpu == 0)
        ncpu = 1;
    memset(brand, 0, sizeof(brand));
    cpuid_str(0x80000000u, &a, &b, &c, &d);
    if (a >= 0x80000004u) {
        cpuid_str(0x80000002u, &w[0], &w[1], &w[2], &w[3]);
        cpuid_str(0x80000003u, &w[4], &w[5], &w[6], &w[7]);
        cpuid_str(0x80000004u, &w[8], &w[9], &w[10], &w[11]);
    } else {
        strcpy(brand, "unknown");
    }
    for (unsigned i = 0; i < ncpu; i++) {
        snap_printf(s, "processor\t: %u\n", i);
        snap_printf(s, "model name\t: %s\n", brand);
        snap_append(s, "\n");
    }
}

static void mounts_cb(const char *source, const char *target, const char *fstype,
                      uint32_t flags, void *ctx)
{
    struct proc_snap *s = (struct proc_snap *)ctx;
    (void)flags;
    snap_printf(s, "%s %s %s rw 0 0\n", source ? source : "none", target ? target : "",
                fstype ? fstype : "");
}

static void gen_mounts(struct proc_snap *s)
{
    vfs_mount_list(mounts_cb, s);
}

static void fs_name_cb(const char *name, void *ctx)
{
    struct proc_snap *s = (struct proc_snap *)ctx;
    static const char *const nodev[] = { "devfs", "tmpfs", "ramfs", "proc", NULL };
    int is_nodev = 0;
    for (int i = 0; nodev[i]; i++)
        if (strcmp(name, nodev[i]) == 0)
            is_nodev = 1;
    snap_printf(s, "%s\t%s\n", is_nodev ? "nodev" : "", name);
}

static void gen_filesystems(struct proc_snap *s)
{
    vfs_fs_type_foreach(fs_name_cb, s);
}

static void gen_stat(struct proc_snap *s, struct process *p)
{
    const char *comm = p->comm[0] ? p->comm : "";
    unsigned long long ticks = (unsigned long long)(p->cpu_ns / 10000000ULL);
    /* Поля 1..20 по proc(5). Неизвестные поля = 0. */
    snap_printf(s,
                "%llu (%s) S %llu %llu %llu 0 -1 0 0 0 0 0 %llu 0 0 0 20 0 %d 0 0 0 0\n",
                (unsigned long long)p->pid, comm, (unsigned long long)p->ppid,
                (unsigned long long)p->pgid, (unsigned long long)p->sid, ticks,
                p->thread_count > 0 ? p->thread_count : 1);
}

static void gen_status(struct proc_snap *s, struct process *p)
{
    const char *comm = p->comm[0] ? p->comm : "";
    snap_printf(s, "Name:\t%s\n", comm);
    snap_append(s, "State:\tS (sleeping)\n");
    snap_printf(s, "Tgid:\t%llu\n", (unsigned long long)p->pid);
    snap_printf(s, "Pid:\t%llu\n", (unsigned long long)p->pid);
    snap_printf(s, "PPid:\t%llu\n", (unsigned long long)p->ppid);
    snap_printf(s, "Uid:\t%u\t%u\t%u\t%u\n", (unsigned)p->cred.uid, (unsigned)p->cred.euid,
                (unsigned)p->cred.euid, (unsigned)p->cred.euid);
    snap_printf(s, "Gid:\t%u\t%u\t%u\t%u\n", (unsigned)p->cred.gid, (unsigned)p->cred.egid,
                (unsigned)p->cred.egid, (unsigned)p->cred.egid);
    snap_printf(s, "Threads:\t%d\n", p->thread_count > 0 ? p->thread_count : 1);
}

static void gen_cmdline(struct proc_snap *s, struct process *p)
{
    /* argv не сохраняется: отдаём путь исполняемого файла с завершающим NUL. */
    snap_append(s, p->exepath);
    snap_append(s, ""); /* гарантирует место и завершающий NUL */
    s->len += 1;
}

static int proc_open(struct vfs_inode *inode, struct vfs_file *file)
{
    int type = PROC_KEY_TYPE(inode->i_private);
    uint64_t pid = PROC_KEY_PID(inode->i_private);
    struct proc_snap *s;
    struct process *p = NULL;
    if (type != PROC_T_VERSION && type != PROC_T_UPTIME && type != PROC_T_MEMINFO &&
        type != PROC_T_CPUINFO && type != PROC_T_MOUNTS && type != PROC_T_FILESYSTEMS &&
        type != PROC_T_STAT && type != PROC_T_STATUS && type != PROC_T_CMDLINE)
        return -EINVAL;
    if (type == PROC_T_STAT || type == PROC_T_STATUS || type == PROC_T_CMDLINE) {
        p = process_by_pid(pid);
        if (!p)
            return -ESRCH;
    }
    s = (struct proc_snap *)calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    switch (type) {
    case PROC_T_VERSION: gen_version(s); break;
    case PROC_T_UPTIME: gen_uptime(s); break;
    case PROC_T_MEMINFO: gen_meminfo(s); break;
    case PROC_T_CPUINFO: gen_cpuinfo(s); break;
    case PROC_T_MOUNTS: gen_mounts(s); break;
    case PROC_T_FILESYSTEMS: gen_filesystems(s); break;
    case PROC_T_STAT: gen_stat(s, p); break;
    case PROC_T_STATUS: gen_status(s, p); break;
    case PROC_T_CMDLINE: gen_cmdline(s, p); break;
    default: break;
    }
    if (!s->buf)
        snap_append(s, "");
    file->f_private = s;
    return 0;
}

static int proc_release(struct vfs_file *file)
{
    struct proc_snap *s = (struct proc_snap *)file->f_private;
    if (s) {
        free(s->buf);
        free(s);
        file->f_private = NULL;
    }
    return 0;
}

static ssize_t proc_read(struct vfs_file *file, void *buf, size_t count)
{
    struct proc_snap *s = (struct proc_snap *)file->f_private;
    size_t n;
    if (!s)
        return -EIO;
    if (file->f_pos >= s->len)
        return 0;
    n = s->len - (size_t)file->f_pos;
    if (n > count)
        n = count;
    memcpy(buf, s->buf + file->f_pos, n);
    file->f_pos += n;
    return (ssize_t)n;
}

/* readlink: self -> pid текущего процесса; exe -> путь исполняемого файла. */
static int proc_readlink(struct vfs_inode *inode, char *buf, size_t size)
{
    int type = PROC_KEY_TYPE(inode->i_private);
    uint64_t pid = PROC_KEY_PID(inode->i_private);
    const char *src = NULL;
    char tmp[PROCESS_PATH_MAX + 16];
    struct process *p;
    size_t n;

    if (type == PROC_T_SELF) {
        struct process *cur = process_current();
        if (!cur)
            return -ESRCH;
        snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)cur->pid);
        src = tmp;
    } else if (type == PROC_T_EXE) {
        p = process_by_pid(pid);
        if (!p)
            return -ESRCH;
        src = p->exepath;
    } else {
        return -EINVAL;
    }
    n = strlen(src);
    if (n > size)
        n = size;
    memcpy(buf, src, n);
    return (int)n;
}

static int proc_getattr(struct vfs_inode *inode, struct vfs_stat *st)
{
    memset(st, 0, sizeof(*st));
    st->dev = inode->sb ? inode->sb->dev : 0;
    st->ino = inode->ino;
    st->mode = inode->mode;
    st->nlink = inode->nlink;
    st->uid = 0;
    st->gid = 0;
    st->size = 0;
    st->atime = inode->atime;
    st->mtime = inode->mtime;
    st->ctime = inode->ctime;
    return 0;
}

static int proc_setattr(struct vfs_dentry *dentry, struct vfs_iattr *attr)
{
    (void)dentry;
    (void)attr;
    return -EROFS;
}

static int proc_mkdir_op(struct vfs_dentry *dentry, vfs_mode_t mode)
{
    (void)dentry;
    (void)mode;
    return -EROFS;
}

static int proc_create_op(struct vfs_dentry *dentry, vfs_mode_t mode)
{
    (void)dentry;
    (void)mode;
    return -EROFS;
}

static int proc_unlink_op(struct vfs_dentry *dentry)
{
    (void)dentry;
    return -EROFS;
}

static int proc_rmdir_op(struct vfs_dentry *dentry)
{
    (void)dentry;
    return -EROFS;
}

/* Листинг: ".", "..", статические файлы корня, self, затем pid-каталоги. */
struct proc_iter_ctx {
    vfs_filldir_t cb;
    void *ctx;
    uint64_t pos;
    int stop;
};

static void proc_pid_iter_cb(struct process *p, void *ctx)
{
    struct proc_iter_ctx *it = (struct proc_iter_ctx *)ctx;
    char name[24];
    if (it->stop)
        return;
    snprintf(name, sizeof(name), "%llu", (unsigned long long)p->pid);
    if (it->cb(it->ctx, name, (unsigned int)strlen(name), proc_ino(PROC_KEY(p->pid, PROC_T_PIDDIR)),
               DT_DIR, it->pos) != 0) {
        it->stop = 1;
        return;
    }
    it->pos++;
}

static int proc_iterate(struct vfs_file *file, void *ctx, vfs_filldir_t cb)
{
    uintptr_t key = (uintptr_t)file->f_inode->i_private;
    int type = PROC_KEY_TYPE(key);
    uint64_t pid = PROC_KEY_PID(key);
    uint64_t pos = 0;
    struct proc_iter_ctx it;

    if (cb(ctx, ".", 1, proc_ino(key), DT_DIR, pos) != 0)
        return 0;
    pos++;
    if (cb(ctx, "..", 2, proc_ino(PROC_KEY(0, PROC_T_ROOT)), DT_DIR, pos) != 0)
        return 0;
    pos++;

    if (type == PROC_T_ROOT) {
        for (int i = 0; i < ROOT_COUNT; i++) {
            unsigned int dt = (s_root_entries[i].mode & S_IFMT_X) == S_IFLNK ? DT_LNK : DT_REG;
            if (cb(ctx, s_root_entries[i].name, (unsigned int)strlen(s_root_entries[i].name),
                   proc_ino(PROC_KEY(0, s_root_entries[i].type)), dt, pos) != 0)
                return 0;
            pos++;
        }
        it.cb = cb;
        it.ctx = ctx;
        it.pos = pos;
        it.stop = 0;
        process_list_foreach(proc_pid_iter_cb, &it);
        return 0;
    }
    if (type == PROC_T_PIDDIR) {
        for (int i = 0; i < PID_COUNT; i++) {
            unsigned int dt = (s_pid_entries[i].mode & S_IFMT_X) == S_IFLNK ? DT_LNK : DT_REG;
            if (cb(ctx, s_pid_entries[i].name, (unsigned int)strlen(s_pid_entries[i].name),
                   proc_ino(PROC_KEY(pid, s_pid_entries[i].type)), dt, pos) != 0)
                return 0;
            pos++;
        }
    }
    return 0;
}

static struct inode_operations proc_inode_ops = {
    .lookup = proc_lookup,
    .create = proc_create_op,
    .mkdir = proc_mkdir_op,
    .rmdir = proc_rmdir_op,
    .unlink = proc_unlink_op,
    .readlink = proc_readlink,
    .getattr = proc_getattr,
    .setattr = proc_setattr,
};

static struct file_operations proc_dir_ops = {
    .iterate = proc_iterate,
};

static struct file_operations proc_file_ops = {
    .open = proc_open,
    .release = proc_release,
    .read = proc_read,
};

/* ---------- суперблок ---------- */

static int proc_statfs(struct vfs_super *sb, struct vfs_statfs *st)
{
    (void)sb;
    memset(st, 0, sizeof(*st));
    st->block_size = 4096;
    strncpy(st->fstype, "proc", sizeof(st->fstype) - 1);
    return 0;
}

static struct super_operations proc_super_ops = {
    .statfs = proc_statfs,
};

static int proc_mount_fn(struct vfs_mount *mnt, const char *source, const char *options,
                         uint32_t flags)
{
    struct vfs_super *sb = mnt->sb;
    (void)source;
    (void)options;
    (void)flags;
    sb->s_op = &proc_super_ops;
    sb->s_data = NULL;
    sb->s_root = proc_make_inode(sb, PROC_KEY(0, PROC_T_ROOT), S_IFDIR | 0555);
    if (!sb->s_root)
        return -ENOMEM;
    return 0;
}

struct vfs_fs_type vfs_fs_proc_type = {
    .name = "proc",
    .mount = proc_mount_fn,
};
