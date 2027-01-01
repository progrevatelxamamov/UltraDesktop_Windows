#ifndef FS_VFS_H
#define FS_VFS_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifndef _SSIZE_T_DEFINED
#define _SSIZE_T_DEFINED
#ifndef LWIP_HDR_ARCH_H
typedef long ssize_t;
#endif
#endif
#ifndef SSIZE_MAX
#define SSIZE_MAX 0x7fffffffffffffffL
#endif

#define VFS_PATH_MAX 1024
#define VFS_NAME_MAX 256
#define VFS_MAX_MOUNTS 16
#define VFS_MAX_SYMLINKS 40
#define VFS_MAX_FDS 64

#define S_IFMT 0170000
#define S_IFSOCK 0140000
#define S_IFLNK 0120000
#define S_IFREG 0100000
#define S_IFBLK 0060000
#define S_IFDIR 0040000
#define S_IFCHR 0020000
#define S_IFIFO 0010000
#define S_ISUID 0004000
#define S_ISGID 0002000
#define S_ISVTX 0001000
#define S_IRWXU 0000700
#define S_IRUSR 0000400
#define S_IWUSR 0000200
#define S_IXUSR 0000100
#define S_IRGRP 0000040
#define S_IWGRP 0000020
#define S_IXGRP 0000010
#define S_IROTH 0000004
#define S_IWOTH 0000002
#define S_IXOTH 0000001
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#define S_ISBLK(m) (((m) & S_IFMT) == S_IFBLK)
#define S_ISCHR(m) (((m) & S_IFMT) == S_IFCHR)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)
#define S_ISSOCK(m) (((m) & S_IFMT) == S_IFSOCK)

#define MAY_EXEC 0x01
#define MAY_WRITE 0x02
#define MAY_READ 0x04

#define O_RDONLY 00
#define O_WRONLY 01
#define O_RDWR 02
#define O_ACCMODE 03
#define O_CREAT 0100
#define O_EXCL 0200
#define O_TRUNC 01000
#define O_APPEND 02000
#define O_NONBLOCK 04000
#define O_DIRECTORY 0200000
#define O_NOFOLLOW 0400000

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define DT_UNKNOWN 0
#define DT_FIFO 1
#define DT_CHR 2
#define DT_DIR 4
#define DT_BLK 6
#define DT_REG 8
#define DT_LNK 10
#define DT_SOCK 12

#define ATTR_MODE 0x01
#define ATTR_UID 0x02
#define ATTR_GID 0x04
#define ATTR_SIZE 0x08
#define ATTR_ATIME 0x10
#define ATTR_MTIME 0x20

#define VFS_RDONLY 0x01

typedef uint32_t vfs_mode_t;
typedef uint32_t vfs_uid_t;
typedef uint32_t vfs_gid_t;
typedef uint64_t vfs_ino_t;
typedef uint64_t vfs_dev_t;

struct vfs_inode;
struct vfs_dentry;
struct vfs_file;
struct vfs_super;
struct vfs_mount;
struct vfs_fs_type;

struct vfs_stat {
    vfs_dev_t dev;
    vfs_ino_t ino;
    vfs_mode_t mode;
    uint32_t nlink;
    vfs_uid_t uid;
    vfs_gid_t gid;
    vfs_dev_t rdev;
    uint64_t size;
    int64_t atime;
    int64_t mtime;
    int64_t ctime;
};

struct vfs_statfs {
    uint64_t block_size;
    uint64_t blocks;
    uint64_t blocks_free;
    uint64_t files;
    uint64_t files_free;
    char fstype[16];
};

struct vfs_iattr {
    uint32_t valid;
    vfs_mode_t mode;
    vfs_uid_t uid;
    vfs_gid_t gid;
    uint64_t size;
    int64_t atime;
    int64_t mtime;
};

typedef int (*vfs_filldir_t)(void *ctx, const char *name, unsigned int name_len,
                             vfs_ino_t ino, uint32_t type, uint64_t pos);

struct inode_operations {
    int (*lookup)(struct vfs_inode *dir, struct vfs_dentry *dentry);
    int (*create)(struct vfs_dentry *dentry, vfs_mode_t mode);
    int (*mkdir)(struct vfs_dentry *dentry, vfs_mode_t mode);
    int (*rmdir)(struct vfs_dentry *dentry);
    int (*unlink)(struct vfs_dentry *dentry);
    int (*rename)(struct vfs_dentry *old_dentry, struct vfs_dentry *new_dir,
                  struct vfs_dentry *new_dentry);
    int (*symlink)(const char *target, struct vfs_dentry *dentry);
    int (*link)(struct vfs_dentry *old_dentry, struct vfs_dentry *new_dentry);
    int (*mknod)(struct vfs_dentry *dentry, vfs_mode_t mode, vfs_dev_t rdev);
    int (*readlink)(struct vfs_inode *inode, char *buf, size_t size);
    int (*getattr)(struct vfs_inode *inode, struct vfs_stat *st);
    int (*setattr)(struct vfs_dentry *dentry, struct vfs_iattr *attr);
    void (*destroy_inode)(struct vfs_inode *inode);
};

struct file_operations {
    int (*open)(struct vfs_inode *inode, struct vfs_file *file);
    int (*release)(struct vfs_file *file);
    ssize_t (*read)(struct vfs_file *file, void *buf, size_t count);
    ssize_t (*write)(struct vfs_file *file, const void *buf, size_t count);
    int (*llseek)(struct vfs_file *file, int64_t offset, int whence,
                  uint64_t *new_pos);
    int (*iterate)(struct vfs_file *file, void *ctx, vfs_filldir_t filldir);
    int (*fsync)(struct vfs_file *file);
    /* Готовность к poll(2)/epoll: биты Linux POLLIN/POLLOUT/POLLERR/POLLHUP. */
    unsigned (*poll)(struct vfs_file *file, unsigned events);
};

struct super_operations {
    int (*statfs)(struct vfs_super *sb, struct vfs_statfs *st);
    int (*sync_fs)(struct vfs_super *sb);
    void (*put_super)(struct vfs_super *sb);
};

struct vfs_inode {
    struct vfs_super *sb;
    vfs_ino_t ino;
    vfs_mode_t mode;
    vfs_uid_t uid;
    vfs_gid_t gid;
    uint64_t size;
    uint32_t nlink;
    vfs_dev_t rdev;
    int64_t atime;
    int64_t mtime;
    int64_t ctime;
    const struct inode_operations *i_op;
    const struct file_operations *i_fop;
    void *i_private;
    uint32_t refcount;
};

struct vfs_dentry {
    struct vfs_dentry *d_parent;
    struct vfs_dentry *d_next;
    struct vfs_mount *d_mount;
    struct vfs_inode *d_inode;
    char *d_name;
    bool d_persistent;
};

struct vfs_file {
    struct vfs_dentry *f_dentry;
    struct vfs_dentry *f_walk_list;
    struct vfs_inode *f_inode;
    const struct file_operations *f_op;
    uint64_t f_pos;
    int f_flags;
    void *f_private;
    uint32_t refcount;
};

struct vfs_super {
    struct vfs_fs_type *fs_type;
    const struct super_operations *s_op;
    struct vfs_inode *s_root;
    struct vfs_dentry *s_root_dentry;
    void *s_data;
    vfs_dev_t dev;
    uint32_t flags;
    uint32_t refcount;
};

struct vfs_mount {
    struct vfs_fs_type *fs_type;
    struct vfs_super *sb;
    struct vfs_dentry *mnt_root;
    struct vfs_dentry *mnt_mountpoint;
    struct vfs_dentry *mnt_walk_list;
    char *source;
    char *target;
    uint32_t flags;
    struct vfs_mount *mnt_next;
};

struct vfs_fs_type {
    const char *name;
    int (*mount)(struct vfs_mount *mnt, const char *source,
                 const char *options, uint32_t flags);
    struct vfs_fs_type *next;
};

extern struct vfs_fs_type vfs_fs_devfs_type;
extern struct vfs_fs_type vfs_fs_ext4_type;
extern struct vfs_fs_type vfs_fs_fat_type;
extern struct vfs_fs_type vfs_fs_tmpfs_type;
extern struct vfs_fs_type vfs_fs_ramfs_type;
extern struct vfs_fs_type vfs_fs_proc_type;
extern struct vfs_fs_type vfs_fs_sysfs_type;

typedef void (*vfs_mount_cb_t)(const char *source, const char *target,
                               const char *fstype, uint32_t flags, void *ctx);

void vfs_init(void);
int vfs_register_fs(struct vfs_fs_type *type);
void vfs_fs_type_foreach(void (*cb)(const char *name, void *ctx), void *ctx);
int vfs_mount(const char *source, const char *target, const char *fstype,
              uint32_t flags, const char *options);
int vfs_umount(const char *target);
void vfs_mount_list(vfs_mount_cb_t cb, void *ctx);
int64_t vfs_now_sec(void);
struct vfs_inode *vfs_alloc_inode(struct vfs_super *sb);
struct vfs_dentry *vfs_alloc_dentry(struct vfs_dentry *parent, const char *name);
void vfs_inode_put(struct vfs_inode *inode);
void vfs_dentry_put_chain(struct vfs_dentry *head);
void vfs_lock(void);
void vfs_unlock(void);
vfs_uid_t vfs_current_uid(void);
vfs_gid_t vfs_current_gid(void);
void vfs_set_current_uid(vfs_uid_t uid);
void vfs_set_current_gid(vfs_gid_t gid);
uint32_t vfs_umask_get(void);
uint32_t vfs_umask_set(uint32_t mask);

int vfs_open(const char *path, int flags, vfs_mode_t mode);
int vfs_close(int fd);
ssize_t vfs_read(int fd, void *buf, size_t count);
ssize_t vfs_write(int fd, const void *buf, size_t count);
int64_t vfs_lseek(int fd, int64_t offset, int whence);
int vfs_fsync(int fd);
struct vfs_file *vfs_fd_file(int fd);
int vfs_iterate(int fd, void *ctx, vfs_filldir_t filldir);
int vfs_stat(const char *path, struct vfs_stat *st);
int vfs_lstat(const char *path, struct vfs_stat *st);
int vfs_fstat(int fd, struct vfs_stat *st);
int vfs_access(const char *path, int mask);
int vfs_mkdir(const char *path, vfs_mode_t mode);
int vfs_rmdir(const char *path);
int vfs_unlink(const char *path);
int vfs_rename(const char *old_path, const char *new_path);
int vfs_link(const char *old_path, const char *new_path);
int vfs_symlink(const char *target, const char *path);
ssize_t vfs_readlink(const char *path, char *buf, size_t size);
int vfs_mknod(const char *path, vfs_mode_t mode, vfs_dev_t rdev);
int vfs_chdir(const char *path);
int vfs_getcwd(char *buf, size_t size);
int vfs_chmod(const char *path, vfs_mode_t mode);
int vfs_chown(const char *path, vfs_uid_t uid, vfs_gid_t gid);
int vfs_truncate(const char *path, uint64_t size);
int vfs_utimes(const char *path, int64_t atime, int64_t mtime);
int vfs_statfs(const char *path, struct vfs_statfs *st);
int vfs_sync(void);

#endif
