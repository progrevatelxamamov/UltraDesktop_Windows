#include <fs/vfs.h>
#include <fs/vfsdev.h>
#include <services/partservice.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ff.h>
#include <diskio.h>

#ifndef ENAMETOOLONG
#define ENAMETOOLONG 36
#endif
#ifndef ESPIPE
#define ESPIPE 29
#endif

#define FAT_PATH_MAX 1024

extern int fatdisk_attach(disk_t *disk, uint64_t base_bytes, uint64_t size_bytes);
extern void fatdisk_detach(int pdrv);

struct fatfs_data {
    disk_t *disk;
    uint64_t part_offset;
    uint64_t part_size;
    int pdrv;
    FATFS *fs;
};

struct fatfs_inode {
    char *path;
};

struct fatfs_file {
    FIL fil;
    bool is_dir;
    bool opened;
};

static int fr_to_errno(FRESULT fr)
{
    switch (fr) {
    case FR_OK:
        return 0;
    case FR_DISK_ERR:
    case FR_INT_ERR:
        return -EIO;
    case FR_NOT_READY:
    case FR_INVALID_DRIVE:
    case FR_NOT_ENABLED:
    case FR_NO_FILESYSTEM:
        return -ENODEV;
    case FR_NO_FILE:
    case FR_NO_PATH:
        return -ENOENT;
    case FR_INVALID_NAME:
    case FR_INVALID_PARAMETER:
        return -EINVAL;
    case FR_DENIED:
        return -EACCES;
    case FR_EXIST:
        return -EEXIST;
    case FR_INVALID_OBJECT:
        return -EBADF;
    case FR_WRITE_PROTECTED:
        return -EROFS;
    case FR_MKFS_ABORTED:
        return -EINVAL;
    case FR_LOCKED:
        return -EBUSY;
    case FR_TOO_MANY_OPEN_FILES:
        return -EMFILE;
    default:
        return -EIO;
    }
}

static int64_t days_from_civil(int y, int m, int d)
{
    int64_t yy = y;
    yy -= m <= 2;
    int64_t era = (yy >= 0 ? yy : yy - 399) / 400;
    uint64_t yoe = (uint64_t)(yy - era * 400);
    uint64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + (uint64_t)d - 1;
    uint64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static int64_t fat_to_unix(WORD fdate, WORD ftime)
{
    int y = 1980 + ((fdate >> 9) & 0x7F);
    int mo = (fdate >> 5) & 0x0F;
    int d = fdate & 0x1F;
    int hh = (ftime >> 11) & 0x1F;
    int mi = (ftime >> 5) & 0x3F;
    int ss = (ftime & 0x1F) * 2;
    if (mo < 1 || mo > 12 || d < 1 || d > 31)
        return 0;
    return days_from_civil(y, mo, d) * 86400 + hh * 3600 + mi * 60 + ss;
}

static void unix_to_fat(int64_t sec, WORD *fdate, WORD *ftime)
{
    if (sec < 0)
        sec = 0;
    int64_t days = sec / 86400;
    int64_t rem = sec % 86400;
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint64_t doe = (uint64_t)(z - era * 146097);
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = (int64_t)yoe + era * 400;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint64_t mp = (5 * doy + 2) / 153;
    uint64_t dd = doy - (153 * mp + 2) / 5 + 1;
    uint64_t mm = mp < 10 ? mp + 3 : mp - 9;
    yy += (mm <= 2);
    int y = (int)yy;
    if (y < 1980) {
        y = 1980;
        mm = 1;
        dd = 1;
    }
    if (y > 2107)
        y = 2107;
    int hh = (int)(rem / 3600);
    int mi = (int)((rem % 3600) / 60);
    int ss = (int)(rem % 60);
    *fdate = (WORD)(((y - 1980) << 9) | (mm << 5) | dd);
    *ftime = (WORD)((hh << 11) | (mi << 5) | (ss / 2));
}

static uint64_t hash_path(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static int build_path(struct vfs_super *sb, struct vfs_dentry *d, char *buf,
                      size_t sz)
{
    struct fatfs_data *data = sb->s_data;
    const char *names[32];
    int depth = 0;
    struct vfs_dentry *cur = d;
    while (cur && cur != sb->s_root_dentry) {
        if (cur->d_name && cur->d_name[0]) {
            if (depth >= 32)
                return -ENAMETOOLONG;
            names[depth++] = cur->d_name;
        }
        cur = cur->d_parent;
    }
    int off = snprintf(buf, sz, "%d:/", data->pdrv);
    if (off < 0 || (size_t)off >= sz)
        return -ENAMETOOLONG;
    for (int i = depth - 1; i >= 0; i--) {
        size_t nl = strlen(names[i]);
        if ((size_t)off + nl + 2 > sz)
            return -ENAMETOOLONG;
        memcpy(buf + off, names[i], nl);
        off += (int)nl;
        if (i > 0)
            buf[off++] = '/';
    }
    buf[off] = '\0';
    return 0;
}

static void fat_destroy_inode(struct vfs_inode *inode)
{
    struct fatfs_inode *priv = inode->i_private;
    if (priv) {
        free(priv->path);
        free(priv);
        inode->i_private = NULL;
    }
}

static const struct file_operations fat_file_fops;
static const struct file_operations fat_dir_fops;

static void fill_from_finfo(struct vfs_inode *inode, FILINFO *fno)
{
    bool is_dir = (fno->fattrib & AM_DIR) != 0;
    vfs_mode_t mode = is_dir ? S_IFDIR : S_IFREG;
    mode |= is_dir ? 0777 : 0666;
    if (fno->fattrib & AM_RDO)
        mode &= ~0222;
    inode->mode = mode;
    inode->uid = 0;
    inode->gid = 0;
    inode->size = is_dir ? 0 : fno->fsize;
    inode->nlink = is_dir ? 2 : 1;
    inode->rdev = 0;
    inode->mtime = fat_to_unix(fno->fdate, fno->ftime);
    inode->atime = inode->mtime;
    inode->ctime = inode->mtime;
    inode->i_fop = is_dir ? &fat_dir_fops : &fat_file_fops;
}

static struct inode_operations fat_inode_ops;

static struct vfs_inode *make_inode(struct vfs_super *sb, const char *path,
                                    FILINFO *fno)
{
    struct fatfs_inode *priv = calloc(1, sizeof(*priv));
    if (!priv)
        return NULL;
    priv->path = strdup(path);
    if (!priv->path) {
        free(priv);
        return NULL;
    }
    struct vfs_inode *inode = vfs_alloc_inode(sb);
    if (!inode) {
        free(priv->path);
        free(priv);
        return NULL;
    }
    inode->ino = hash_path(path);
    inode->i_op = &fat_inode_ops;
    inode->i_private = priv;
    fill_from_finfo(inode, fno);
    return inode;
}

static int fill_dentry_inode(struct vfs_dentry *dentry)
{
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[FAT_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    FILINFO fno;
    FRESULT fr = f_stat(path, &fno);
    if (fr)
        return fr_to_errno(fr);
    dentry->d_inode = make_inode(sb, path, &fno);
    return dentry->d_inode ? 0 : -ENOMEM;
}

static int fat_lookup(struct vfs_inode *dir, struct vfs_dentry *dentry)
{
    (void)dir;
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[FAT_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err) {
        kprintf(0, "[fat] lookup %s: путь не построен (%d)\n\r",
                dentry->d_name ? dentry->d_name : "?", err);
        return err;
    }
    kprintf(0, "[fat] lookup %s: запрос\n\r", path);
    FILINFO fno;
    FRESULT fr = f_stat(path, &fno);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
        kprintf(0, "[fat] lookup %s: не найден (%d)\n\r", path, (int)fr);
        return 0;
    }
    if (fr) {
        kprintf(0, "[fat] lookup %s: отказ f_stat (%d)\n\r", path, (int)fr);
        return fr_to_errno(fr);
    }
    dentry->d_inode = make_inode(sb, path, &fno);
    if (!dentry->d_inode) {
        kprintf(0, "[fat] lookup %s: нет памяти под inode\n\r", path);
        return -ENOMEM;
    }
    kprintf(0, "[fat] lookup %s: найден %s, размер %llu\n\r", path,
            (fno.fattrib & AM_DIR) ? "каталог" : "файл",
            (unsigned long long)fno.fsize);
    return 0;
}

static int fat_create(struct vfs_dentry *dentry, vfs_mode_t mode)
{
    (void)mode;
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[FAT_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    FIL fil;
    FRESULT fr = f_open(&fil, path, FA_CREATE_NEW | FA_WRITE | FA_READ);
    if (fr)
        return fr_to_errno(fr);
    f_close(&fil);
    return fill_dentry_inode(dentry);
}

static int fat_mkdir(struct vfs_dentry *dentry, vfs_mode_t mode)
{
    (void)mode;
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[FAT_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    FRESULT fr = f_mkdir(path);
    if (fr)
        return fr_to_errno(fr);
    return fill_dentry_inode(dentry);
}

static int fat_unlink(struct vfs_dentry *dentry)
{
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[FAT_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    FRESULT fr = f_unlink(path);
    if (fr)
        return fr_to_errno(fr);
    return 0;
}

static int fat_rmdir(struct vfs_dentry *dentry)
{
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[FAT_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    DIR dp;
    FRESULT fr = f_opendir(&dp, path);
    if (!fr) {
        FILINFO fno;
        fr = f_readdir(&dp, &fno);
        bool empty = true;
        if (!fr && fno.fname[0]) {
            if (strcmp(fno.fname, ".") && strcmp(fno.fname, ".."))
                empty = false;
        }
        f_closedir(&dp);
        if (!empty)
            return -ENOTEMPTY;
    }
    fr = f_unlink(path);
    if (fr)
        return fr_to_errno(fr);
    return 0;
}

static int fat_rename(struct vfs_dentry *old_dentry,
                      struct vfs_dentry *new_dir,
                      struct vfs_dentry *new_dentry)
{
    (void)new_dir;
    struct vfs_super *sb = old_dentry->d_inode->sb;
    char old_path[FAT_PATH_MAX], new_path[FAT_PATH_MAX];
    int err = build_path(sb, old_dentry, old_path, sizeof(old_path));
    if (err)
        return err;
    err = build_path(sb, new_dentry, new_path, sizeof(new_path));
    if (err)
        return err;
    FRESULT fr = f_rename(old_path, new_path);
    if (fr)
        return fr_to_errno(fr);
    return 0;
}

static int fat_getattr(struct vfs_inode *inode, struct vfs_stat *st)
{
    struct fatfs_inode *priv = inode->i_private;
    FILINFO fno;
    FRESULT fr = f_stat(priv->path, &fno);
    if (fr)
        return fr_to_errno(fr);
    fill_from_finfo(inode, &fno);
    st->mode = inode->mode;
    st->uid = inode->uid;
    st->gid = inode->gid;
    st->size = inode->size;
    st->nlink = inode->nlink;
    st->rdev = 0;
    st->atime = inode->atime;
    st->mtime = inode->mtime;
    st->ctime = inode->ctime;
    return 0;
}

static int fat_setattr(struct vfs_dentry *dentry, struct vfs_iattr *attr)
{
    struct vfs_super *sb = dentry->d_inode->sb;
    char path[FAT_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    FRESULT fr;
    if ((attr->valid & ATTR_SIZE)) {
        if (S_ISDIR(dentry->d_inode->mode))
            return -EISDIR;
        FIL fil;
        fr = f_open(&fil, path, FA_OPEN_EXISTING | FA_WRITE);
        if (fr)
            return fr_to_errno(fr);
        fr = f_lseek(&fil, (FSIZE_t)attr->size);
        if (!fr)
            fr = f_truncate(&fil);
        f_close(&fil);
        if (fr)
            return fr_to_errno(fr);
    }
    if ((attr->valid & ATTR_MODE)) {
        BYTE want = (attr->mode & 0222) ? 0 : AM_RDO;
        fr = f_chmod(path, want, AM_RDO);
        if (fr)
            return fr_to_errno(fr);
    }
    if ((attr->valid & ATTR_MTIME)) {
        FILINFO fno;
        memset(&fno, 0, sizeof(fno));
        unix_to_fat(attr->mtime, &fno.fdate, &fno.ftime);
        fr = f_utime(path, &fno);
        if (fr)
            return fr_to_errno(fr);
    }
    return 0;
}

static struct inode_operations fat_inode_ops = {
    .lookup = fat_lookup,
    .create = fat_create,
    .mkdir = fat_mkdir,
    .rmdir = fat_rmdir,
    .unlink = fat_unlink,
    .rename = fat_rename,
    .getattr = fat_getattr,
    .setattr = fat_setattr,
    .destroy_inode = fat_destroy_inode,
};

static int fat_file_open(struct vfs_inode *inode, struct vfs_file *file)
{
    struct fatfs_file *priv = calloc(1, sizeof(*priv));
    if (!priv)
        return -ENOMEM;
    priv->is_dir = S_ISDIR(inode->mode);
    if (priv->is_dir) {
        file->f_private = priv;
        return 0;
    }
    struct fatfs_inode *ip = inode->i_private;
    int acc = file->f_flags & O_ACCMODE;
    BYTE mode = 0;
    if (acc == O_RDONLY)
        mode |= FA_READ;
    else if (acc == O_WRONLY)
        mode |= FA_WRITE;
    else
        mode |= FA_READ | FA_WRITE;
    if (file->f_flags & O_CREAT)
        mode |= (file->f_flags & O_EXCL) ? FA_CREATE_NEW : FA_OPEN_ALWAYS;
    if (file->f_flags & O_APPEND) {
        mode |= FA_OPEN_APPEND;
        mode |= FA_WRITE;
    }
    FRESULT fr = f_open(&priv->fil, ip->path, mode);
    if (fr) {
        free(priv);
        return fr_to_errno(fr);
    }
    priv->opened = true;
    file->f_private = priv;
    file->f_pos = priv->fil.fptr;
    return 0;
}

static int fat_file_release(struct vfs_file *file)
{
    struct fatfs_file *priv = file->f_private;
    if (!priv)
        return 0;
    if (priv->opened)
        f_close(&priv->fil);
    free(priv);
    file->f_private = NULL;
    return 0;
}

static ssize_t fat_file_read(struct vfs_file *file, void *buf, size_t count)
{
    struct fatfs_file *priv = file->f_private;
    if (!priv || priv->is_dir || !priv->opened)
        return -EISDIR;
    size_t total = 0;
    uint8_t *p = buf;
    while (total < count) {
        size_t chunk = count - total;
        if (chunk > 32768)
            chunk = 32768;
        UINT br = 0;
        FRESULT fr = f_read(&priv->fil, p + total, (UINT)chunk, &br);
        if (fr) {
            if (total)
                break;
            return fr_to_errno(fr);
        }
        total += br;
        if (br < chunk)
            break;
    }
    file->f_pos = priv->fil.fptr;
    return (ssize_t)total;
}

static ssize_t fat_file_write(struct vfs_file *file, const void *buf,
                              size_t count)
{
    struct fatfs_file *priv = file->f_private;
    if (!priv || priv->is_dir || !priv->opened)
        return -EISDIR;
    size_t total = 0;
    const uint8_t *p = buf;
    while (total < count) {
        size_t chunk = count - total;
        if (chunk > 32768)
            chunk = 32768;
        UINT bw = 0;
        FRESULT fr = f_write(&priv->fil, p + total, (UINT)chunk, &bw);
        if (fr) {
            if (total)
                break;
            return fr_to_errno(fr);
        }
        total += bw;
        if (bw < chunk)
            break;
    }
    file->f_pos = priv->fil.fptr;
    file->f_inode->size = priv->fil.obj.objsize;
    return (ssize_t)total;
}

static int fat_file_llseek(struct vfs_file *file, int64_t offset, int whence,
                           uint64_t *new_pos)
{
    struct fatfs_file *priv = file->f_private;
    if (!priv || priv->is_dir || !priv->opened)
        return -ESPIPE;
    int64_t base;
    if (whence == SEEK_SET)
        base = 0;
    else if (whence == SEEK_CUR)
        base = (int64_t)priv->fil.fptr;
    else if (whence == SEEK_END)
        base = (int64_t)priv->fil.obj.objsize;
    else
        return -EINVAL;
    int64_t target = base + offset;
    if (target < 0)
        return -EINVAL;
    FRESULT fr = f_lseek(&priv->fil, (FSIZE_t)target);
    if (fr)
        return fr_to_errno(fr);
    *new_pos = (uint64_t)target;
    return 0;
}

static int fat_file_fsync(struct vfs_file *file)
{
    struct fatfs_file *priv = file->f_private;
    if (!priv || !priv->opened)
        return 0;
    FRESULT fr = f_sync(&priv->fil);
    if (fr)
        return fr_to_errno(fr);
    return 0;
}

static const struct file_operations fat_file_fops = {
    .open = fat_file_open,
    .release = fat_file_release,
    .read = fat_file_read,
    .write = fat_file_write,
    .llseek = fat_file_llseek,
    .fsync = fat_file_fsync,
};

static int fat_dir_iterate(struct vfs_file *file, void *ctx,
                           vfs_filldir_t filldir)
{
    struct fatfs_inode *ip = file->f_inode->i_private;
    uint64_t pos = 0;
    if (filldir(ctx, ".", 1, file->f_inode->ino, DT_DIR, pos) != 0)
        return 0;
    pos++;
    if (filldir(ctx, "..", 2, file->f_inode->ino, DT_DIR, pos) != 0)
        return 0;
    pos++;
    DIR dp;
    FRESULT fr = f_opendir(&dp, ip->path);
    if (fr) {
        kprintf(0, "[fat] readdir %s: отказ f_opendir (%d)\n\r", ip->path,
                (int)fr);
        return fr_to_errno(fr);
    }
    kprintf(0, "[fat] readdir %s: каталог открыт\n\r", ip->path);
    FILINFO fno;
    int count = 0;
    for (;;) {
        fr = f_readdir(&dp, &fno);
        if (fr) {
            kprintf(0, "[fat] readdir %s: отказ f_readdir (%d)\n\r", ip->path,
                    (int)fr);
            f_closedir(&dp);
            return fr_to_errno(fr);
        }
        if (!fno.fname[0])
            break;
        if (!strcmp(fno.fname, ".") || !strcmp(fno.fname, ".."))
            continue;
        uint32_t dt = (fno.fattrib & AM_DIR) ? DT_DIR : DT_REG;
        char full[FAT_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", ip->path, fno.fname);
        kprintf(0, "[fat] readdir %s: элемент %s (%s, размер %llu)\n\r",
                ip->path, fno.fname,
                (dt == DT_DIR) ? "каталог" : "файл",
                (unsigned long long)fno.fsize);
        if (filldir(ctx, fno.fname, strlen(fno.fname), hash_path(full), dt,
                    pos) != 0) {
            kprintf(0, "[fat] readdir %s: остановлен filldir на %s\n\r",
                    ip->path, fno.fname);
            break;
        }
        pos++;
        count++;
    }
    f_closedir(&dp);
    kprintf(0, "[fat] readdir %s: готово, элементов %d\n\r", ip->path, count);
    return 0;
}

static const struct file_operations fat_dir_fops = {
    .open = fat_file_open,
    .release = fat_file_release,
    .iterate = fat_dir_iterate,
    .fsync = fat_file_fsync,
};

static int fat_statfs(struct vfs_super *sb, struct vfs_statfs *st)
{
    struct fatfs_data *data = sb->s_data;
    char drv[8];
    snprintf(drv, sizeof(drv), "%d:", data->pdrv);
    DWORD nclst = 0;
    FATFS *fs_ptr = NULL;
    FRESULT fr = f_getfree(drv, &nclst, &fs_ptr);
    if (fr)
        return fr_to_errno(fr);
    FATFS *fs = data->fs;
    uint32_t ss = fs->ssize ? fs->ssize : 512;
    uint32_t csize = fs->csize ? fs->csize : 1;
    st->block_size = (uint64_t)ss * csize;
    st->blocks = fs->n_fatent > 2 ? fs->n_fatent - 2 : 0;
    st->blocks_free = nclst;
    st->files = st->blocks;
    st->files_free = 0;
    return 0;
}

static int fat_sync_fs(struct vfs_super *sb)
{
    struct fatfs_data *data = sb->s_data;
    if (!data || !data->disk)
        return 0;
    if (disk_flush(data->disk) != 0)
        return -EIO;
    return 0;
}

static void fat_put_super(struct vfs_super *sb)
{
    struct fatfs_data *data = sb->s_data;
    if (!data)
        return;
    sb->s_data = NULL;
    if (data->fs) {
        char drv[8];
        snprintf(drv, sizeof(drv), "%d:", data->pdrv);
        f_mount(NULL, drv, 0);
        free(data->fs);
        data->fs = NULL;
    }
    if (data->pdrv >= 0)
        fatdisk_detach(data->pdrv);
    free(data);
}

static const struct super_operations fat_super_ops = {
    .statfs = fat_statfs,
    .sync_fs = fat_sync_fs,
    .put_super = fat_put_super,
};

static int fat_mount_fn(struct vfs_mount *mnt, const char *source,
                        const char *options, uint32_t flags)
{
    (void)options;
    (void)flags;
    kprintf(0, "[fat] mount: запрос, источник %s\n\r", source ? source : "(нет)");
    struct fatfs_data *data = calloc(1, sizeof(*data));
    if (!data) {
        kprintf(0, "[fat] mount: отказ, нет памяти под данные тома\n\r");
        return -ENOMEM;
    }
    data->pdrv = -1;
    struct vfs_super *sb = mnt->sb;
    sb->s_op = &fat_super_ops;
    sb->s_data = data;
    if (!source || !*source) {
        kprintf(0, "[fat] mount: отказ, источник не задан\n\r");
        fat_put_super(sb);
        return -ENODEV;
    }
    uint64_t off = 0, size = 0;
    int err = part_get_block(source, &data->disk, &off, &size);
    if (err) {
        kprintf(0, "[fat] mount %s: отказ part_get_block (%d)\n\r", source, err);
        fat_put_super(sb);
        return err;
    }
    kprintf(0, "[fat] mount %s: раздел смещение %llu, размер %llu\n\r", source,
            (unsigned long long)off, (unsigned long long)size);
    data->part_offset = off;
    data->part_size = size;
    data->pdrv = fatdisk_attach(data->disk, off, size);
    if (data->pdrv < 0) {
        kprintf(0, "[fat] mount %s: отказ fatdisk_attach (%d)\n\r", source,
                data->pdrv);
        fat_put_super(sb);
        return -ENODEV;
    }
    kprintf(0, "[fat] mount %s: диск подключён как %d:\n\r", source, data->pdrv);
    data->fs = calloc(1, sizeof(FATFS));
    if (!data->fs) {
        kprintf(0, "[fat] mount %s: отказ, нет памяти под FATFS\n\r", source);
        fat_put_super(sb);
        return -ENOMEM;
    }
    char drv[8];
    snprintf(drv, sizeof(drv), "%d:", data->pdrv);
    FRESULT fr = f_mount(data->fs, drv, 1);
    if (fr) {
        kprintf(0, "[fat] mount %s: отказ f_mount (%d)\n\r", drv, (int)fr);
        fat_put_super(sb);
        return fr_to_errno(fr);
    }
    kprintf(0, "[fat] mount %s: f_mount успешно\n\r", drv);
    char rootpath[32];
    snprintf(rootpath, sizeof(rootpath), "%d:/", data->pdrv);
    FILINFO fno;
    memset(&fno, 0, sizeof(fno));
    fr = f_stat(rootpath, &fno);
    if (fr) {
        kprintf(0, "[fat] mount %s: f_stat корня (%d), считаем каталогом\n\r",
                rootpath, (int)fr);
        memset(&fno, 0, sizeof(fno));
        fno.fattrib = AM_DIR;
    } else {
        kprintf(0, "[fat] mount %s: корень найден\n\r", rootpath);
    }
    sb->s_root = make_inode(sb, rootpath, &fno);
    if (!sb->s_root) {
        kprintf(0, "[fat] mount %s: отказ, нет памяти под корневой inode\n\r", rootpath);
        fat_put_super(sb);
        return -ENOMEM;
    }
    sb->dev = data->disk ? (vfs_dev_t)((8ULL << 32) | data->disk->id) : 0;
    kprintf(0, "[fat] mount %s: смонтирован\n\r", source);
    return 0;
}

struct vfs_fs_type vfs_fs_fat_type = {
    .name = "fat",
    .mount = fat_mount_fn,
};
