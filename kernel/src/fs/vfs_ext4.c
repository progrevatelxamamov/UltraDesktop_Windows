#include <fs/vfs.h>
#include <fs/vfsdev.h>
#include <services/partservice.h>
#include <string.h>
#include <stdlib.h>
#include <kpcontrol.h>
#include <scheduler/scheduler.h>
#include <stdio.h>
#include <stb.h>
#include <ext4.h>
#include <ext4_blockdev.h>
#include <ext4_inode.h>

#ifndef EBADF
#define EBADF 9
#endif
#ifndef EBUSY
#define EBUSY 16
#endif
#ifndef EXDEV
#define EXDEV 18
#endif
#ifndef ENAMETOOLONG
#define ENAMETOOLONG 36
#endif
#ifndef ELOOP
#define ELOOP 40
#endif
#ifndef EOPNOTSUPP
#define EOPNOTSUPP 95
#endif
#ifndef ESPIPE
#define ESPIPE 29
#endif

#define EXT4FS_MP_MAX 64
#define EXT4FS_PATH_MAX 1024

struct ext4fs_rec_mutex {
    kp_semaphore_t sem;
    volatile uint64_t owner;
    volatile uint32_t depth;
};

struct ext4fs_data {
    disk_t *disk;
    uint64_t part_offset;
    uint64_t part_size;
    struct ext4_blockdev bdev;
    struct ext4_blockdev_iface iface;
    uint8_t *ph_bbuf;
    char mp[EXT4FS_MP_MAX];
    char dev_name[16];
    struct ext4_sblock *esb;
    bool registered;
    bool mounted;
    bool journal_started;
    struct ext4fs_rec_mutex bd_lock;
};

struct ext4fs_inode {
    uint32_t ino;
    char path[];
};

struct ext4fs_file {
    ext4_file f;
    bool is_dir;
};

static struct ext4fs_rec_mutex s_ext4_lock;
static bool s_ext4_lock_ready;
static int s_ext4_dev_counter;

static uint64_t ext4fs_tid(void)
{
    thread_t *t = sched_get_current();
    return t ? t->tid : 0;
}

static void rec_mutex_init(struct ext4fs_rec_mutex *m)
{
    m->sem.count = 1;
    m->owner = (uint64_t)-1;
    m->depth = 0;
}

static void rec_mutex_lock(struct ext4fs_rec_mutex *m)
{
    uint64_t tid = ext4fs_tid();
    if (m->owner == tid) {
        m->depth++;
        return;
    }
    kp_sem_wait(&m->sem, 0xFFFF);
    m->owner = tid;
    m->depth = 1;
}

static void rec_mutex_unlock(struct ext4fs_rec_mutex *m)
{
    if (m->depth == 0)
        return;
    m->depth--;
    if (m->depth == 0) {
        m->owner = (uint64_t)-1;
        kp_sem_signal(&m->sem);
    }
}

static void ext4fs_global_lock(void)
{
    if (!s_ext4_lock_ready) {
        rec_mutex_init(&s_ext4_lock);
        s_ext4_lock_ready = true;
    }
    rec_mutex_lock(&s_ext4_lock);
}

static void ext4fs_global_unlock(void)
{
    rec_mutex_unlock(&s_ext4_lock);
}

static const struct ext4_lock s_ext4_locks = {
    .lock = ext4fs_global_lock,
    .unlock = ext4fs_global_unlock,
};

static struct ext4fs_data *data_of(struct ext4_blockdev *bdev)
{
    return (struct ext4fs_data *)((char *)bdev -
                                  __builtin_offsetof(struct ext4fs_data, bdev));
}

static int bd_open(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return 0;
}

static int bd_close(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return 0;
}

static int bd_lock(struct ext4_blockdev *bdev)
{
    rec_mutex_lock(&data_of(bdev)->bd_lock);
    return 0;
}

static int bd_unlock(struct ext4_blockdev *bdev)
{
    rec_mutex_unlock(&data_of(bdev)->bd_lock);
    return 0;
}

/* Диагностика ошибок блочного уровня: первые несколько строк в лог. */
static int s_bd_err_logs;

static int bd_read(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id,
                   uint32_t blk_cnt)
{
    struct ext4fs_data *data = data_of(bdev);
    uint64_t off = data->part_offset + blk_id * data->iface.ph_bsize;
    uint64_t len = (uint64_t)blk_cnt * data->iface.ph_bsize;
    if (off + len > data->part_offset + data->part_size) {
        if (s_bd_err_logs++ < 8)
            kprintf(0, "[ext4] чтение за пределами раздела: блок %llu, %u шт.\n\r",
                    (unsigned long long)blk_id, blk_cnt);
        return EIO;
    }
    int rc = disk_read_bytes(data->disk, off, (size_t)len, buf);
    if (rc != 0) {
        if (s_bd_err_logs++ < 8)
            kprintf(0, "[ext4] ошибка чтения диска: блок %llu, %u шт., код %d\n\r",
                    (unsigned long long)blk_id, blk_cnt, rc);
        return EIO;
    }
    return 0;
}

static int bd_write(struct ext4_blockdev *bdev, const void *buf,
                    uint64_t blk_id, uint32_t blk_cnt)
{
    struct ext4fs_data *data = data_of(bdev);
    if (data->disk->read_only)
        return EROFS;
    uint64_t off = data->part_offset + blk_id * data->iface.ph_bsize;
    uint64_t len = (uint64_t)blk_cnt * data->iface.ph_bsize;
    if (off + len > data->part_offset + data->part_size)
        return EIO;
    if (disk_write_bytes(data->disk, off, (size_t)len, buf) != 0)
        return EIO;
    return 0;
}

static int neg(int rc)
{
    return rc ? -rc : 0;
}

static int build_path(struct vfs_super *sb, struct vfs_dentry *d, char *buf,
                      size_t sz)
{
    struct ext4fs_data *data = sb->s_data;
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
    size_t off = strlen(data->mp);
    if (off + 1 > sz)
        return -ENAMETOOLONG;
    memcpy(buf, data->mp, off);
    for (int i = depth - 1; i >= 0; i--) {
        size_t nl = strlen(names[i]);
        if (off + nl + 1 > sz)
            return -ENAMETOOLONG;
        memcpy(buf + off, names[i], nl);
        off += nl;
        if (i > 0) {
            buf[off++] = '/';
        }
    }
    buf[off] = '\0';
    return 0;
}

static uint32_t dt_from_ext4(uint8_t t)
{
    switch (t) {
    case EXT4_DE_REG_FILE:
        return DT_REG;
    case EXT4_DE_DIR:
        return DT_DIR;
    case EXT4_DE_CHRDEV:
        return DT_CHR;
    case EXT4_DE_BLKDEV:
        return DT_BLK;
    case EXT4_DE_FIFO:
        return DT_FIFO;
    case EXT4_DE_SOCK:
        return DT_SOCK;
    case EXT4_DE_SYMLINK:
        return DT_LNK;
    default:
        return DT_UNKNOWN;
    }
}

static const struct file_operations ext4_file_fops;
static const struct file_operations ext4_dir_fops;

static void fill_inode_fields(struct vfs_inode *inode, struct ext4fs_data *data,
                              struct ext4_inode *raw)
{
    inode->mode = ext4_inode_get_mode(data->esb, raw);
    inode->uid = ext4_inode_get_uid(raw);
    inode->gid = ext4_inode_get_gid(raw);
    inode->size = ext4_inode_get_size(data->esb, raw);
    inode->nlink = ext4_inode_get_links_cnt(raw);
    inode->atime = (int64_t)ext4_inode_get_access_time(raw);
    inode->mtime = (int64_t)ext4_inode_get_modif_time(raw);
    inode->ctime = (int64_t)ext4_inode_get_change_inode_time(raw);
    inode->rdev = ext4_inode_get_dev(raw);
    inode->i_fop = S_ISDIR(inode->mode) ? &ext4_dir_fops : &ext4_file_fops;
}

static void ext4_destroy_inode(struct vfs_inode *inode)
{
    free(inode->i_private);
    inode->i_private = NULL;
}

static struct inode_operations ext4_inode_ops;

static struct vfs_inode *make_inode(struct vfs_super *sb, const char *path,
                                    uint32_t ino, struct ext4_inode *raw)
{
    struct ext4fs_data *data = sb->s_data;
    struct ext4fs_inode *priv =
        malloc(sizeof(*priv) + strlen(path) + 1);
    if (!priv)
        return NULL;
    priv->ino = ino;
    strcpy(priv->path, path);
    struct vfs_inode *inode = vfs_alloc_inode(sb);
    if (!inode) {
        free(priv);
        return NULL;
    }
    inode->ino = ino;
    inode->i_op = &ext4_inode_ops;
    inode->i_private = priv;
    fill_inode_fields(inode, data, raw);
    return inode;
}

static int fill_dentry_inode(struct vfs_dentry *dentry)
{
    struct vfs_super *sb = dentry->d_inode ? dentry->d_inode->sb : NULL;
    (void)sb;
    struct vfs_inode *parent_inode = dentry->d_parent->d_inode;
    sb = parent_inode->sb;
    char path[EXT4FS_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    uint32_t ino = 0;
    struct ext4_inode raw;
    int rc = ext4_raw_inode_fill(path, &ino, &raw);
    if (rc)
        return neg(rc);
    dentry->d_inode = make_inode(sb, path, ino, &raw);
    return dentry->d_inode ? 0 : -ENOMEM;
}

static int ext4_lookup(struct vfs_inode *dir, struct vfs_dentry *dentry)
{
    (void)dir;
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[EXT4FS_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    uint32_t ino = 0;
    struct ext4_inode raw;
    int rc = ext4_raw_inode_fill(path, &ino, &raw);
    if (rc == ENOENT) {
        kprintf(0, "[ext4] lookup %s: not found\n\r", path);
        return 0;
    }
    if (rc)
        return neg(rc);
    dentry->d_inode = make_inode(sb, path, ino, &raw);
    return dentry->d_inode ? 0 : -ENOMEM;
}

static int ext4_create(struct vfs_dentry *dentry, vfs_mode_t mode)
{
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[EXT4FS_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    ext4_file f;
    int rc = ext4_fopen2(&f, path, O_RDWR | O_CREAT);
    if (rc)
        return neg(rc);
    ext4_fclose(&f);
    rc = ext4_mode_set(path, mode & 07777);
    if (rc)
        return neg(rc);
    return fill_dentry_inode(dentry);
}

static int ext4_mkdir(struct vfs_dentry *dentry, vfs_mode_t mode)
{
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[EXT4FS_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    int rc = ext4_dir_mk(path);
    if (rc)
        return neg(rc);
    rc = ext4_mode_set(path, mode & 07777);
    if (rc)
        return neg(rc);
    return fill_dentry_inode(dentry);
}

static int ext4_rmdir(struct vfs_dentry *dentry)
{
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[EXT4FS_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    return neg(ext4_dir_rm(path));
}

static int ext4_unlink(struct vfs_dentry *dentry)
{
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[EXT4FS_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    return neg(ext4_fremove(path));
}

static int ext4_rename(struct vfs_dentry *old_dentry,
                       struct vfs_dentry *new_dir,
                       struct vfs_dentry *new_dentry)
{
    (void)new_dir;
    struct vfs_super *sb = old_dentry->d_inode->sb;
    char old_path[EXT4FS_PATH_MAX], new_path[EXT4FS_PATH_MAX];
    int err = build_path(sb, old_dentry, old_path, sizeof(old_path));
    if (err)
        return err;
    err = build_path(sb, new_dentry, new_path, sizeof(new_path));
    if (err)
        return err;
    return neg(ext4_frename(old_path, new_path));
}

static int ext4_symlink(const char *target, struct vfs_dentry *dentry)
{
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[EXT4FS_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    int rc = ext4_fsymlink(target, path);
    if (rc)
        return neg(rc);
    return fill_dentry_inode(dentry);
}

static int ext4_link(struct vfs_dentry *old_dentry,
                     struct vfs_dentry *new_dentry)
{
    struct vfs_super *sb = old_dentry->d_inode->sb;
    char old_path[EXT4FS_PATH_MAX], new_path[EXT4FS_PATH_MAX];
    int err = build_path(sb, old_dentry, old_path, sizeof(old_path));
    if (err)
        return err;
    err = build_path(sb, new_dentry, new_path, sizeof(new_path));
    if (err)
        return err;
    int rc = ext4_flink(old_path, new_path);
    if (rc)
        return neg(rc);
    return fill_dentry_inode(new_dentry);
}

static int ext4fs_mknod(struct vfs_dentry *dentry, vfs_mode_t mode,
                      vfs_dev_t rdev)
{
    struct vfs_super *sb = dentry->d_parent->d_inode->sb;
    char path[EXT4FS_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    int filetype;
    if (S_ISCHR(mode))
        filetype = EXT4_DE_CHRDEV;
    else if (S_ISBLK(mode))
        filetype = EXT4_DE_BLKDEV;
    else if (S_ISFIFO(mode))
        filetype = EXT4_DE_FIFO;
    else if (S_ISSOCK(mode))
        filetype = EXT4_DE_SOCK;
    else
        return -EINVAL;
    int rc = ext4_mknod(path, filetype, (uint32_t)rdev);
    if (rc)
        return neg(rc);
    rc = ext4_mode_set(path, mode & 07777);
    if (rc)
        return neg(rc);
    return fill_dentry_inode(dentry);
}

static int ext4fs_readlink(struct vfs_inode *inode, char *buf, size_t size)
{
    struct ext4fs_inode *priv = inode->i_private;
    if (!priv)
        return -EINVAL;
    size_t rcnt = 0;
    int rc = ext4_readlink(priv->path, buf, size, &rcnt);
    if (rc)
        return neg(rc);
    if (rcnt > size)
        rcnt = size;
    return (int)rcnt;
}

static int ext4_getattr(struct vfs_inode *inode, struct vfs_stat *st)
{
    struct ext4fs_inode *priv = inode->i_private;
    struct ext4fs_data *data = inode->sb->s_data;
    uint32_t ino = 0;
    struct ext4_inode raw;
    int rc = ext4_raw_inode_fill(priv->path, &ino, &raw);
    if (rc)
        return neg(rc);
    fill_inode_fields(inode, data, &raw);
    st->mode = inode->mode;
    st->uid = inode->uid;
    st->gid = inode->gid;
    st->size = inode->size;
    st->nlink = inode->nlink;
    st->rdev = inode->rdev;
    st->atime = inode->atime;
    st->mtime = inode->mtime;
    st->ctime = inode->ctime;
    return 0;
}

static int ext4_setattr(struct vfs_dentry *dentry, struct vfs_iattr *attr)
{
    struct vfs_super *sb = dentry->d_inode->sb;
    char path[EXT4FS_PATH_MAX];
    int err = build_path(sb, dentry, path, sizeof(path));
    if (err)
        return err;
    int rc = 0;
    if ((attr->valid & ATTR_MODE) && !rc)
        rc = ext4_mode_set(path, attr->mode & 07777);
    if ((attr->valid & (ATTR_UID | ATTR_GID)) && !rc) {
        uint32_t ino = 0;
        struct ext4_inode raw;
        rc = ext4_raw_inode_fill(path, &ino, &raw);
        if (!rc) {
            uint32_t uid = (attr->valid & ATTR_UID) ? attr->uid
                                                    : ext4_inode_get_uid(&raw);
            uint32_t gid = (attr->valid & ATTR_GID) ? attr->gid
                                                    : ext4_inode_get_gid(&raw);
            rc = ext4_owner_set(path, uid, gid);
        }
    }
    if ((attr->valid & ATTR_SIZE) && !rc) {
        if (S_ISDIR(dentry->d_inode->mode))
            return -EISDIR;
        ext4_file f;
        rc = ext4_fopen2(&f, path, O_RDWR);
        if (!rc) {
            rc = ext4_ftruncate(&f, attr->size);
            int rc2 = ext4_fclose(&f);
            if (!rc)
                rc = rc2;
        }
    }
    if ((attr->valid & ATTR_ATIME) && !rc)
        rc = ext4_atime_set(path, (uint32_t)attr->atime);
    if ((attr->valid & ATTR_MTIME) && !rc)
        rc = ext4_mtime_set(path, (uint32_t)attr->mtime);
    return neg(rc);
}

static struct inode_operations ext4_inode_ops = {
    .lookup = ext4_lookup,
    .create = ext4_create,
    .mkdir = ext4_mkdir,
    .rmdir = ext4_rmdir,
    .unlink = ext4_unlink,
    .rename = ext4_rename,
    .symlink = ext4_symlink,
    .link = ext4_link,
    .mknod = ext4fs_mknod,
    .readlink = ext4fs_readlink,
    .getattr = ext4_getattr,
    .setattr = ext4_setattr,
    .destroy_inode = ext4_destroy_inode,
};

static int ext4_file_open(struct vfs_inode *inode, struct vfs_file *file)
{
    struct ext4fs_file *priv = calloc(1, sizeof(*priv));
    if (!priv)
        return -ENOMEM;
    priv->is_dir = S_ISDIR(inode->mode);
    if (priv->is_dir) {
        file->f_private = priv;
        return 0;
    }
    struct ext4fs_inode *ip = inode->i_private;
    int fl = file->f_flags & (O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND);
    int rc = ext4_fopen2(&priv->f, ip->path, fl);
    if (rc) {
        free(priv);
        return neg(rc);
    }
    file->f_private = priv;
    file->f_pos = ext4_ftell(&priv->f);
    return 0;
}

static int ext4_file_release(struct vfs_file *file)
{
    struct ext4fs_file *priv = file->f_private;
    if (!priv)
        return 0;
    if (!priv->is_dir)
        ext4_fclose(&priv->f);
    free(priv);
    file->f_private = NULL;
    return 0;
}

static ssize_t ext4_file_read(struct vfs_file *file, void *buf, size_t count)
{
    struct ext4fs_file *priv = file->f_private;
    if (!priv || priv->is_dir)
        return -EISDIR;
    size_t n = 0;
    int rc = ext4_fread(&priv->f, buf, count, &n);
    if (rc)
        return neg(rc);
    file->f_pos = ext4_ftell(&priv->f);
    return (ssize_t)n;
}

static ssize_t ext4_file_write(struct vfs_file *file, const void *buf,
                               size_t count)
{
    struct ext4fs_file *priv = file->f_private;
    if (!priv || priv->is_dir)
        return -EISDIR;
    size_t n = 0;
    int rc = ext4_fwrite(&priv->f, buf, count, &n);
    if (rc)
        return neg(rc);
    file->f_pos = ext4_ftell(&priv->f);
    struct ext4fs_inode *ip = file->f_inode->i_private;
    if (ip)
        file->f_inode->size = ext4_fsize(&priv->f);
    return (ssize_t)n;
}

static int ext4_file_llseek(struct vfs_file *file, int64_t offset, int whence,
                            uint64_t *new_pos)
{
    struct ext4fs_file *priv = file->f_private;
    if (!priv || priv->is_dir)
        return -ESPIPE;
    int64_t base;
    if (whence == SEEK_SET) {
        base = 0;
    } else if (whence == SEEK_CUR) {
        base = (int64_t)priv->f.fpos;
    } else if (whence == SEEK_END) {
        struct ext4fs_data *data = file->f_inode->sb->s_data;
        struct ext4fs_inode *ip = file->f_inode->i_private;
        uint32_t ino = 0;
        struct ext4_inode raw;
        int rc = ext4_raw_inode_fill(ip->path, &ino, &raw);
        if (rc)
            return neg(rc);
        base = (int64_t)ext4_inode_get_size(data->esb, &raw);
        priv->f.fsize = (uint64_t)base;
    } else {
        return -EINVAL;
    }
    int64_t target = base + offset;
    if (target < 0)
        return -EINVAL;
    priv->f.fpos = (uint64_t)target;
    *new_pos = (uint64_t)target;
    return 0;
}

static int ext4_file_fsync(struct vfs_file *file)
{
    struct ext4fs_data *data = file->f_inode->sb->s_data;
    int rc = ext4_cache_flush(data->mp);
    if (rc)
        return neg(rc);
    if (data->disk && disk_flush(data->disk) != 0)
        return -EIO;
    return 0;
}

static const struct file_operations ext4_file_fops = {
    .open = ext4_file_open,
    .release = ext4_file_release,
    .read = ext4_file_read,
    .write = ext4_file_write,
    .llseek = ext4_file_llseek,
    .fsync = ext4_file_fsync,
};

static int ext4_dir_iterate(struct vfs_file *file, void *ctx,
                            vfs_filldir_t filldir)
{
    struct ext4fs_inode *ip = file->f_inode->i_private;
    ext4_dir dir;
    int rc = ext4_dir_open(&dir, ip->path);
    if (rc)
        return neg(rc);
    uint64_t pos = 0;
    const ext4_direntry *e;
    while ((e = ext4_dir_entry_next(&dir)) != NULL) {
        if (filldir(ctx, (const char *)e->name, e->name_length, e->inode,
                    dt_from_ext4(e->inode_type), pos) != 0)
            break;
        pos++;
    }
    ext4_dir_close(&dir);
    return 0;
}

static const struct file_operations ext4_dir_fops = {
    .open = ext4_file_open,
    .release = ext4_file_release,
    .iterate = ext4_dir_iterate,
    .fsync = ext4_file_fsync,
};

static int ext4_statfs(struct vfs_super *sb, struct vfs_statfs *st)
{
    struct ext4fs_data *data = sb->s_data;
    struct ext4_mount_stats ms;
    int rc = ext4_mount_point_stats(data->mp, &ms);
    if (rc)
        return neg(rc);
    st->block_size = ms.block_size;
    st->blocks = ms.blocks_count;
    st->blocks_free = ms.free_blocks_count;
    st->files = ms.inodes_count;
    st->files_free = ms.free_inodes_count;
    return 0;
}

static int ext4_sync_fs(struct vfs_super *sb)
{
    struct ext4fs_data *data = sb->s_data;
    if (!data)
        return 0;
    int rc = 0;
    if (data->mounted)
        rc = ext4_cache_flush(data->mp);
    if (rc)
        return neg(rc);
    if (data->disk && disk_flush(data->disk) != 0)
        return -EIO;
    return 0;
}

static void ext4_put_super(struct vfs_super *sb)
{
    struct ext4fs_data *data = sb->s_data;
    if (!data)
        return;
    sb->s_data = NULL;
    if (data->mounted) {
        ext4_cache_flush(data->mp);
        if (data->journal_started)
            ext4_journal_stop(data->mp);
        ext4_umount(data->mp);
        data->mounted = false;
        data->journal_started = false;
    }
    if (data->registered) {
        ext4_device_unregister(data->dev_name);
        data->registered = false;
    }
    free(data->ph_bbuf);
    free(data);
}

static const struct super_operations ext4_super_ops = {
    .statfs = ext4_statfs,
    .sync_fs = ext4_sync_fs,
    .put_super = ext4_put_super,
};

static int ext4_mount_fn(struct vfs_mount *mnt, const char *source,
                         const char *options, uint32_t flags)
{
    (void)options;
    struct ext4fs_data *data = calloc(1, sizeof(*data));
    if (!data)
        return -ENOMEM;
    struct vfs_super *sb = mnt->sb;
    sb->s_op = &ext4_super_ops;
    sb->s_data = data;
    if (!source || !*source) {
        ext4_put_super(sb);
        return -ENODEV;
    }
    uint64_t off = 0, size = 0;
    int err = part_get_block(source, &data->disk, &off, &size);
    if (err) {
        ext4_put_super(sb);
        return err;
    }
    data->part_offset = off;
    data->part_size = size;
    const char *target = mnt->target ? mnt->target : "/";
    size_t tlen = strlen(target);
    int need_slash = (tlen == 0 || target[tlen - 1] != '/') ? 1 : 0;
    if (tlen + need_slash + 1 > sizeof(data->mp)) {
        ext4_put_super(sb);
        return -ENAMETOOLONG;
    }
    memcpy(data->mp, target, tlen);
    if (need_slash)
        data->mp[tlen++] = '/';
    data->mp[tlen] = '\0';
    snprintf(data->dev_name, sizeof(data->dev_name), "e%d", s_ext4_dev_counter++);
    data->iface.open = bd_open;
    data->iface.bread = bd_read;
    data->iface.bwrite = bd_write;
    data->iface.close = bd_close;
    data->iface.lock = bd_lock;
    data->iface.unlock = bd_unlock;
    data->iface.ph_bsize = data->disk->sector_size ? data->disk->sector_size : 512;
    data->iface.ph_bcnt = size / data->iface.ph_bsize;
    data->ph_bbuf = malloc(data->iface.ph_bsize);
    if (!data->ph_bbuf) {
        ext4_put_super(sb);
        return -ENOMEM;
    }
    data->iface.ph_bbuf = data->ph_bbuf;
    data->bdev.bdif = &data->iface;
    data->bdev.part_offset = off;
    data->bdev.part_size = size;
    rec_mutex_init(&data->bd_lock);
    bool ro = (flags & VFS_RDONLY) != 0;
    int rc = ext4_device_register(&data->bdev, data->dev_name);
    if (rc) {
        ext4_put_super(sb);
        return neg(rc);
    }
    data->registered = true;
    rc = ext4_mount(data->dev_name, data->mp, ro);
    if (rc) {
        kprintf(0, "[ext4] шаг mount (%s): код %d\n\r", ro ? "ro" : "rw", rc);
        ext4_put_super(sb);
        return neg(rc);
    }
    data->mounted = true;
    if (!s_ext4_lock_ready) {
        rec_mutex_init(&s_ext4_lock);
        s_ext4_lock_ready = true;
    }
    ext4_mount_setup_locks(data->mp, &s_ext4_locks);
    rc = ext4_get_sblock(data->mp, &data->esb);
    if (rc) {
        kprintf(0, "[ext4] шаг get_sblock: код %d\n\r", rc);
        ext4_put_super(sb);
        return neg(rc);
    }
    rc = ext4_recover(data->mp);
    if (rc)
        kprintf(0, "[ext4] recover %s rc=%d\n\r", data->mp, rc);
    if (!ro) {
        rc = ext4_journal_start(data->mp);
        if (!rc)
            data->journal_started = true;
        else
            kprintf(0, "[ext4] journal_start %s rc=%d\n\r", data->mp, rc);
    }
    uint32_t ino = 0;
    struct ext4_inode raw;
    rc = ext4_raw_inode_fill(data->mp, &ino, &raw);
    if (rc) {
        kprintf(0, "[ext4] шаг корневой inode: код %d\n\r", rc);
        ext4_put_super(sb);
        return neg(rc);
    }
    sb->s_root = make_inode(sb, data->mp, ino, &raw);
    if (!sb->s_root) {
        ext4_put_super(sb);
        return -ENOMEM;
    }
    sb->dev = data->disk ? (vfs_dev_t)((8ULL << 32) | data->disk->id) : 0;
    return 0;
}

struct vfs_fs_type vfs_fs_ext4_type = {
    .name = "ext4",
    .mount = ext4_mount_fn,
};
