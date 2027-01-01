/* Небольшие вызовы, которые не требуют подсистем, но нужны для совместимости:
   ustat, sysfs, acct, quotactl, set_mempolicy.

   Ограничения: в ядре нет устройств с номерами dev_t для ustat (EINVAL); квоты
   не поддерживаются ни одной ФС (кроме Q_SYNC); учёт процессов (acct) не ведётся;
   политика памяти не применяется (один NUMA-узел, принимаются только узел 0 и MPOL_*). */

#include <syscall/syscall.h>
#include <process/process.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>

#define SYSFS_GETFSINDEX 1
#define SYSFS_GETFSNAME  2
#define SYSFS_COUNT      3
#define Q_SYNC_X         0x800001
#define MPOL_MAX_MODE    4   /* MPOL_DEFAULT..MPOL_LOCAL */

static const char *const g_fs_names[] = {"fat", "ext4"};
#define FS_NAME_COUNT ((int)(sizeof(g_fs_names) / sizeof(g_fs_names[0])))

int64_t sys_ustat(struct process *p, uint64_t dev, uint64_t ubuf)
{
    (void)dev;
    if (!p || !sys_user_range_ok(p, ubuf, 32))
        return -EFAULT;
    return -EINVAL; /* нет смонтированной ФС с таким dev_t */
}

int64_t sys_sysfs(struct process *p, uint64_t option, uint64_t a1, uint64_t a2)
{
    char name[32];
    if (option == SYSFS_COUNT)
        return FS_NAME_COUNT;
    if (option == SYSFS_GETFSINDEX) {
        size_t n = 0;
        if (!p)
            return -EFAULT;
        for (;;) {
            char c;
            if (n >= sizeof(name) - 1)
                return -EINVAL;
            if (sys_copy_from_user(p, &c, (const void *)(uintptr_t)(a1 + n), 1) != 0)
                return -EFAULT;
            if (c == 0)
                break;
            name[n++] = c;
        }
        name[n] = 0;
        for (int i = 0; i < FS_NAME_COUNT; i++)
            if (strcmp(name, g_fs_names[i]) == 0)
                return i;
        return -EINVAL;
    }
    if (option == SYSFS_GETFSNAME) {
        size_t len;
        if (a1 >= (uint64_t)FS_NAME_COUNT || !p)
            return -EINVAL;
        len = strlen(g_fs_names[a1]) + 1;
        if (sys_copy_to_user(p, (void *)(uintptr_t)a2, g_fs_names[a1], len) != 0)
            return -EFAULT;
        return 0;
    }
    return -EINVAL;
}

int64_t sys_acct(struct process *p, uint64_t filename)
{
    if (!p)
        return -EPERM;
    if (p->cred.euid != 0)
        return -EPERM;
    if (filename == 0)
        return 0; /* выключить учёт: учёт и так не ведётся */
    return -ENOSYS; /* запись записей учёта не реализована */
}

int64_t sys_quotactl(struct process *p, uint64_t cmd, uint64_t special, uint64_t id, uint64_t addr)
{
    (void)id;
    (void)addr;
    if (!p)
        return -EFAULT;
    if (cmd == Q_SYNC_X)
        return 0;
    if (special == 0)
        return -EFAULT;
    return -ENOSYS; /* ни одна ФС ядра не поддерживает квоты */
}

int64_t sys_set_mempolicy(struct process *p, uint64_t mode, uint64_t nmask, uint64_t maxnode)
{
    int base = (int)(mode & 0xFFFF);
    if (base > MPOL_MAX_MODE)
        return -EINVAL;
    if (nmask && maxnode > 1) {
        uint64_t word = 0;
        if (!p)
            return -EFAULT;
        /* Узел 0 - единственный; биты выше запрещены. */
        if (sys_copy_from_user(p, &word, (const void *)(uintptr_t)nmask, 8) != 0)
            return -EFAULT;
        if (word & ~1ULL)
            return -EINVAL;
    }
    return 0;
}
