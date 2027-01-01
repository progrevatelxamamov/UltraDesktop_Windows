/* procfs: /proc только для чтения, построен на общем API vfs_virt.
 *
 * Статические файлы: version, uptime, loadavg, meminfo, cpuinfo, mounts,
 * filesystems, self (ссылка на текущий pid).
 * Динамический корень: каталоги <pid>/ с stat, status, cmdline, exe (ссылка).
 *
 * Ограничения (честно):
 *  - uptime: второе поле (idle) берётся из учёта простоя планировщика;
 *  - meminfo: Buffers/Cached/Swap* = 0, кэш страниц не учитывается;
 *  - <pid>/stat: state всегда S, starttime/vsize/rss = 0;
 *  - <pid>/cmdline: только путь исполняемого файла (argv не сохраняется);
 *  - loadavg: поле «последний pid» - наибольший из живых процессов. */

#include <fs/vfs.h>
#include <fs/vfs_virt.h>
#include <process/process.h>
#include <scheduler/scheduler.h>
#include <services/globaltimeservice.h>
#include <services/hal_apic.h>
#include <mm/pmm.h>
#include <stb.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

/* ---------- вспомогательные генераторы ---------- */

static void gen_version(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    vfs_virt_puts(o, "UltraDesktop version x86_64\n");
}

static void gen_uptime(struct vfs_virt_out *o, void *ctx)
{
    uint64_t up_ms = time_get_uptime_ns() / 1000000ULL;
    uint64_t idle_ms = sched_get_idle_ns() / 1000000ULL;
    (void)ctx;
    vfs_virt_printf(o, "%llu.%02llu %llu.%02llu\n",
                    (unsigned long long)(up_ms / 1000),
                    (unsigned long long)((up_ms % 1000) / 10),
                    (unsigned long long)(idle_ms / 1000),
                    (unsigned long long)((idle_ms % 1000) / 10));
}

/* loadavg: фиксированная точка 11 бит, как в Linux (FSHIFT = 11). */
static void loadavg_fmt(struct vfs_virt_out *o, uint64_t load)
{
    uint64_t r = load + (1ULL << 11) / 200; /* округление до сотых */
    vfs_virt_printf(o, "%llu.%02llu", (unsigned long long)(r >> 11),
                    (unsigned long long)(((r & 2047) * 100) >> 11));
}

struct pid_max_ctx {
    uint64_t max_pid;
};

static void pid_max_cb(struct process *p, void *ctx)
{
    struct pid_max_ctx *c = (struct pid_max_ctx *)ctx;
    if (p->pid > c->max_pid)
        c->max_pid = p->pid;
}

static void gen_loadavg(struct vfs_virt_out *o, void *ctx)
{
    uint64_t la[3];
    uint32_t running = 0;
    struct pid_max_ctx pm = { 0 };
    (void)ctx;
    sched_get_loadavg(la, &running);
    process_list_foreach(pid_max_cb, &pm);
    loadavg_fmt(o, la[0]);
    vfs_virt_puts(o, " ");
    loadavg_fmt(o, la[1]);
    vfs_virt_puts(o, " ");
    loadavg_fmt(o, la[2]);
    vfs_virt_printf(o, " %u/%u %llu\n", running,
                    (unsigned)sched_get_thread_count(),
                    (unsigned long long)pm.max_pid);
}

static void gen_meminfo(struct vfs_virt_out *o, void *ctx)
{
    unsigned long long total = (unsigned long long)pmm_total_pages() * 4;
    unsigned long long freek = (unsigned long long)pmm_free_pages_count() * 4;
    (void)ctx;
    vfs_virt_printf(o, "MemTotal:       %llu kB\n", total);
    vfs_virt_printf(o, "MemFree:        %llu kB\n", freek);
    vfs_virt_printf(o, "MemAvailable:   %llu kB\n", freek);
    vfs_virt_puts(o, "Buffers:               0 kB\n");
    vfs_virt_puts(o, "Cached:                0 kB\n");
    vfs_virt_puts(o, "SwapTotal:             0 kB\n");
    vfs_virt_puts(o, "SwapFree:              0 kB\n");
}

static void cpuid_regs(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}

static void gen_cpuinfo(struct vfs_virt_out *o, void *ctx)
{
    char brand[49];
    uint32_t a, b, c, d;
    uint32_t *w = (uint32_t *)brand;
    unsigned ncpu = (unsigned)g_lapic_count;
    (void)ctx;
    if (ncpu == 0)
        ncpu = 1;
    memset(brand, 0, sizeof(brand));
    cpuid_regs(0x80000000u, &a, &b, &c, &d);
    if (a >= 0x80000004u) {
        cpuid_regs(0x80000002u, &w[0], &w[1], &w[2], &w[3]);
        cpuid_regs(0x80000003u, &w[4], &w[5], &w[6], &w[7]);
        cpuid_regs(0x80000004u, &w[8], &w[9], &w[10], &w[11]);
    } else {
        strcpy(brand, "unknown");
    }
    for (unsigned i = 0; i < ncpu; i++) {
        vfs_virt_printf(o, "processor\t: %u\n", i);
        vfs_virt_printf(o, "model name\t: %s\n", brand);
        vfs_virt_puts(o, "\n");
    }
}

static void mounts_cb(const char *source, const char *target, const char *fstype,
                      uint32_t flags, void *ctx)
{
    struct vfs_virt_out *o = (struct vfs_virt_out *)ctx;
    (void)flags;
    vfs_virt_printf(o, "%s %s %s rw 0 0\n", source ? source : "none",
                    target ? target : "", fstype ? fstype : "");
}

static void gen_mounts(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    vfs_mount_list(mounts_cb, o);
}

static void fs_name_cb(const char *name, void *ctx)
{
    struct vfs_virt_out *o = (struct vfs_virt_out *)ctx;
    static const char *const nodev[] = { "devfs", "tmpfs", "ramfs", "proc", "sysfs", NULL };
    int is_nodev = 0;
    for (int i = 0; nodev[i]; i++)
        if (strcmp(name, nodev[i]) == 0)
            is_nodev = 1;
    vfs_virt_printf(o, "%s\t%s\n", is_nodev ? "nodev" : "", name);
}

static void gen_filesystems(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    vfs_fs_type_foreach(fs_name_cb, o);
}

/* ---------- каталоги <pid>/ ---------- */

static void gen_stat(struct vfs_virt_out *o, void *ctx)
{
    struct process *p = process_by_pid((uint64_t)(uintptr_t)ctx);
    unsigned long long ticks;
    if (!p)
        return;
    ticks = (unsigned long long)(p->cpu_ns / 10000000ULL);
    /* Поля 1..20 по proc(5). Неизвестные поля = 0. */
    vfs_virt_printf(o,
                    "%llu (%s) S %llu %llu %llu 0 -1 0 0 0 0 0 %llu 0 0 0 20 0 %d 0 0 0 0\n",
                    (unsigned long long)p->pid, p->comm[0] ? p->comm : "",
                    (unsigned long long)p->ppid, (unsigned long long)p->pgid,
                    (unsigned long long)p->sid, ticks,
                    p->thread_count > 0 ? p->thread_count : 1);
}

static void gen_status(struct vfs_virt_out *o, void *ctx)
{
    struct process *p = process_by_pid((uint64_t)(uintptr_t)ctx);
    if (!p)
        return;
    vfs_virt_printf(o, "Name:\t%s\n", p->comm[0] ? p->comm : "");
    vfs_virt_puts(o, "State:\tS (sleeping)\n");
    vfs_virt_printf(o, "Tgid:\t%llu\n", (unsigned long long)p->pid);
    vfs_virt_printf(o, "Pid:\t%llu\n", (unsigned long long)p->pid);
    vfs_virt_printf(o, "PPid:\t%llu\n", (unsigned long long)p->ppid);
    vfs_virt_printf(o, "Uid:\t%u\t%u\t%u\t%u\n", (unsigned)p->cred.uid,
                    (unsigned)p->cred.euid, (unsigned)p->cred.euid, (unsigned)p->cred.euid);
    vfs_virt_printf(o, "Gid:\t%u\t%u\t%u\t%u\n", (unsigned)p->cred.gid,
                    (unsigned)p->cred.egid, (unsigned)p->cred.egid, (unsigned)p->cred.egid);
    vfs_virt_printf(o, "Threads:\t%d\n", p->thread_count > 0 ? p->thread_count : 1);
}

static void gen_cmdline(struct vfs_virt_out *o, void *ctx)
{
    struct process *p = process_by_pid((uint64_t)(uintptr_t)ctx);
    if (!p)
        return;
    /* argv не сохраняется: путь исполняемого файла с завершающим NUL. */
    vfs_virt_write(o, p->exepath, strlen(p->exepath) + 1);
}

static int exe_link(char *buf, size_t size, void *ctx)
{
    struct process *p = process_by_pid((uint64_t)(uintptr_t)ctx);
    size_t n;
    if (!p)
        return -ESRCH;
    n = strlen(p->exepath);
    if (n > size)
        n = size;
    memcpy(buf, p->exepath, n);
    return (int)n;
}

static void pid_dir_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "stat", gen_stat, ctx);
    vfs_virt_emit_file(l, "status", gen_status, ctx);
    vfs_virt_emit_file(l, "cmdline", gen_cmdline, ctx);
    vfs_virt_emit_link(l, "exe", exe_link, ctx);
}

static void root_pid_cb(struct process *p, void *ctx)
{
    struct vfs_virt_lister *l = (struct vfs_virt_lister *)ctx;
    char name[24];
    snprintf(name, sizeof(name), "%llu", (unsigned long long)p->pid);
    vfs_virt_emit_dir(l, name, pid_dir_list, (void *)(uintptr_t)p->pid);
}

static void root_list(struct vfs_virt_lister *l, void *ctx)
{
    (void)ctx;
    process_list_foreach(root_pid_cb, l);
}

static int self_link(char *buf, size_t size, void *ctx)
{
    struct process *cur = process_current();
    char tmp[24];
    size_t n;
    (void)ctx;
    if (!cur)
        return -ESRCH;
    snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)cur->pid);
    n = strlen(tmp);
    if (n > size)
        n = size;
    memcpy(buf, tmp, n);
    return (int)n;
}

void vfs_procfs_register(void)
{
    vfs_virt_file(VIRT_FS_PROC, "version", gen_version, NULL);
    vfs_virt_file(VIRT_FS_PROC, "uptime", gen_uptime, NULL);
    vfs_virt_file(VIRT_FS_PROC, "loadavg", gen_loadavg, NULL);
    vfs_virt_file(VIRT_FS_PROC, "meminfo", gen_meminfo, NULL);
    vfs_virt_file(VIRT_FS_PROC, "cpuinfo", gen_cpuinfo, NULL);
    vfs_virt_file(VIRT_FS_PROC, "mounts", gen_mounts, NULL);
    vfs_virt_file(VIRT_FS_PROC, "filesystems", gen_filesystems, NULL);
    vfs_virt_link(VIRT_FS_PROC, "self", self_link, NULL);
    vfs_virt_dir(VIRT_FS_PROC, "/", root_list, NULL);
}
