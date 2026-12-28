#include <fs/vfsdev.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <scheduler/scheduler.h>
#include <services/inoutservice.h>
#include <services/netservice.h>
#include <stb.h>

#define VFSDEV_SECTOR_BUF 4096
#define VFSDEV_REG_MAX (1024 * 1024)

enum vfsdev_kind {
    KIND_DIR = 0,
    KIND_REG,
    KIND_NULL,
    KIND_ZERO,
    KIND_FULL,
    KIND_CONSOLE,
    KIND_CHAR_GENERIC,
    KIND_BLOCK,
    KIND_INPUT,
    KIND_NET
};

struct vfsdev_node {
    char *name;
    struct vfsdev_node *parent;
    struct vfsdev_node *first_child;
    struct vfsdev_node *next_sibling;
    int kind;
    vfs_mode_t perm;
    vfs_uid_t uid;
    vfs_gid_t gid;
    vfs_ino_t ino;
    vfs_dev_t rdev;
    uint64_t offset;
    uint64_t size;
    disk_t *disk;
    char net_name[16];
    uint8_t *buf;
    uint64_t buf_len;
    uint64_t buf_cap;
    int64_t atime;
    int64_t mtime;
    int64_t ctime;
};

struct vfs_input_event_rec {
    int64_t sec;
    int64_t usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

static struct vfsdev_node *s_root_node;
static struct vfsdev_node *s_dev_node;
static struct vfsdev_node *s_mnt_node;
static struct vfsdev_node *s_input_node;
static struct vfsdev_node *s_net_node;
static vfs_ino_t s_next_ino = 1;

static struct vfsdev_node *node_new(const char *name, int kind, vfs_mode_t perm)
{
    struct vfsdev_node *n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    n->name = strdup(name ? name : "");
    n->kind = kind;
    n->perm = perm;
    n->uid = 0;
    n->gid = 0;
    n->ino = s_next_ino++;
    int64_t now = vfs_now_sec();
    n->atime = now;
    n->mtime = now;
    n->ctime = now;
    return n;
}

static void node_attach(struct vfsdev_node *parent, struct vfsdev_node *child)
{
    child->parent = parent;
    child->next_sibling = parent->first_child;
    parent->first_child = child;
}

static struct vfsdev_node *node_find_child(struct vfsdev_node *parent,
                                           const char *name)
{
    for (struct vfsdev_node *c = parent->first_child; c; c = c->next_sibling) {
        if (!strcmp(c->name, name))
            return c;
    }
    return NULL;
}

static void node_free_tree(struct vfsdev_node *node)
{
    if (!node)
        return;
    struct vfsdev_node *c = node->first_child;
    while (c) {
        struct vfsdev_node *next = c->next_sibling;
        node_free_tree(c);
        c = next;
    }
    free(node->name);
    free(node->buf);
    free(node);
}

static void node_detach(struct vfsdev_node *node)
{
    struct vfsdev_node *p = node->parent;
    if (!p)
        return;
    struct vfsdev_node **link = &p->first_child;
    while (*link && *link != node)
        link = &(*link)->next_sibling;
    if (*link)
        *link = node->next_sibling;
    node->parent = NULL;
    node->next_sibling = NULL;
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

int vfsdev_partition_name(disk_t *disk, int partnum, char *buf, size_t size)
{
    size_t len = strlen(disk->name);
    bool ends_digit = len > 0 && disk->name[len - 1] >= '0' &&
                      disk->name[len - 1] <= '9';
    if (partnum <= 0)
        return snprintf(buf, size, "%s", disk->name);
    if (ends_digit)
        return snprintf(buf, size, "%sp%d", disk->name, partnum);
    return snprintf(buf, size, "%s%d", disk->name, partnum);
}

static int disk_read_at(disk_t *disk, uint64_t byte_off, void *buf, size_t len)
{
    if (disk_read_bytes(disk, byte_off, len, buf) != 0)
        return -EIO;
    return 0;
}

int vfsdev_list_partitions(disk_t *disk, struct vfsdev_partition *out, int max)
{
    if (!disk || !out || max <= 0)
        return 0;
    uint32_t ss = disk->sector_size ? disk->sector_size : 512;
    uint8_t hdr[VFSDEV_SECTOR_BUF];
    if (disk_read_at(disk, 0, hdr, ss < sizeof(hdr) ? ss : sizeof(hdr)) != 0)
        return 0;
    if (hdr[510] != 0x55 || hdr[511] != 0xAA)
        return 0;
    bool has_gpt = false;
    for (int i = 0; i < 4; i++) {
        if (hdr[446 + i * 16 + 4] == 0xEE)
            has_gpt = true;
    }
    int count = 0;
    if (has_gpt) {
        uint8_t gh[512];
        if (disk_read_at(disk, ss, gh, sizeof(gh)) == 0 &&
            !memcmp(gh, "EFI PART", 8)) {
            uint64_t entry_lba = rd64(gh + 72);
            uint32_t num_entries = rd32(gh + 80);
            uint32_t entry_size = rd32(gh + 84);
            if (entry_size < 128)
                entry_size = 128;
            if (num_entries > 128)
                num_entries = 128;
            for (uint32_t i = 0; i < num_entries && count < max; i++) {
                uint8_t ent[128];
                uint64_t off = entry_lba * ss + (uint64_t)i * entry_size;
                if (disk_read_at(disk, off, ent, sizeof(ent)) != 0)
                    break;
                bool empty = true;
                for (int k = 0; k < 16; k++) {
                    if (ent[k]) {
                        empty = false;
                        break;
                    }
                }
                if (empty)
                    continue;
                uint64_t first = rd64(ent + 32);
                uint64_t last = rd64(ent + 40);
                if (last < first)
                    continue;
                struct vfsdev_partition *slot = &out[count++];
                memset(slot, 0, sizeof(*slot));
                slot->index = count;
                slot->offset = first * ss;
                slot->size = (last - first + 1) * ss;
                slot->type = 0xEE;
                vfsdev_partition_name(disk, slot->index, slot->name,
                                      sizeof(slot->name));
            }
            return count;
        }
    }
    for (int i = 0; i < 4 && count < max; i++) {
        const uint8_t *e = hdr + 446 + i * 16;
        uint8_t type = e[4];
        if (!type)
            continue;
        uint32_t lba = rd32(e + 8);
        uint32_t sectors = rd32(e + 12);
        if (!sectors)
            continue;
        struct vfsdev_partition *slot = &out[count++];
        memset(slot, 0, sizeof(*slot));
        slot->index = i + 1;
        slot->offset = (uint64_t)lba * ss;
        slot->size = (uint64_t)sectors * ss;
        slot->type = type;
        vfsdev_partition_name(disk, slot->index, slot->name, sizeof(slot->name));
    }
    return count;
}

static bool all_digits(const char *s)
{
    if (!*s)
        return false;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return false;
    }
    return true;
}

static int parse_dev_name(const char *name, disk_t **disk_out, int *part_out)
{
    disk_t *whole = disk_get_by_name(name);
    if (whole) {
        *disk_out = whole;
        *part_out = 0;
        return 0;
    }
    disk_t *best = NULL;
    int best_part = 0;
    size_t best_len = 0;
    for (uint32_t i = 1; i <= disk_get_count(); i++) {
        disk_t *d = disk_get_by_id(i);
        if (!d)
            continue;
        size_t dl = strlen(d->name);
        if (strncmp(name, d->name, dl) != 0)
            continue;
        const char *rest = name + dl;
        int part = -1;
        if (all_digits(rest))
            part = atoi(rest);
        else if (rest[0] == 'p' && all_digits(rest + 1))
            part = atoi(rest + 1);
        if (part > 0 && dl > best_len) {
            best = d;
            best_part = part;
            best_len = dl;
        }
    }
    if (!best)
        return -ENODEV;
    struct vfsdev_partition parts[16];
    int n = vfsdev_list_partitions(best, parts, 16);
    for (int i = 0; i < n; i++) {
        if (parts[i].index == best_part) {
            *disk_out = best;
            *part_out = best_part;
            return 0;
        }
    }
    return -ENODEV;
}

int vfsdev_get_block(const char *path, disk_t **disk_out,
                     uint64_t *offset_out, uint64_t *size_out)
{
    const char *name = path;
    if (!strncmp(name, "/dev/", 5))
        name += 5;
    else if (!strcmp(name, "/dev"))
        return -EINVAL;
    disk_t *disk = NULL;
    int part = 0;
    int err = parse_dev_name(name, &disk, &part);
    if (err)
        return err;
    if (disk_out)
        *disk_out = disk;
    if (part == 0) {
        if (offset_out)
            *offset_out = 0;
        if (size_out)
            *size_out = disk->capacity_bytes;
        return 0;
    }
    struct vfsdev_partition parts[16];
    int n = vfsdev_list_partitions(disk, parts, 16);
    for (int i = 0; i < n; i++) {
        if (parts[i].index == part) {
            if (offset_out)
                *offset_out = parts[i].offset;
            if (size_out)
                *size_out = parts[i].size;
            return 0;
        }
    }
    return -ENODEV;
}

static vfs_dev_t node_rdev(struct vfsdev_node *node)
{
    switch (node->kind) {
    case KIND_NULL:
        return (1u << 8) | 3;
    case KIND_ZERO:
        return (1u << 8) | 5;
    case KIND_FULL:
        return (1u << 8) | 7;
    case KIND_CONSOLE:
        return (5u << 8) | 1;
    case KIND_INPUT:
        return (13u << 8) | 64;
    case KIND_BLOCK: {
        uint32_t major = 8;
        if (node->disk) {
            if (node->disk->type == DISK_TYPE_NVME)
                major = 259;
            else if (node->disk->type == DISK_TYPE_VIRTIO)
                major = 253;
            else if (node->disk->type == DISK_TYPE_IDE)
                major = 3;
            else if (node->disk->type == DISK_TYPE_RAMDISK)
                major = 1;
        }
        uint32_t minor = (node->disk ? node->disk->id : 0) * 16;
        return ((vfs_dev_t)major << 8) | (minor & 0xFF);
    }
    default:
        return node->rdev;
    }
}

static vfs_mode_t node_mode(struct vfsdev_node *node)
{
    vfs_mode_t type = 0;
    switch (node->kind) {
    case KIND_DIR:
        type = S_IFDIR;
        break;
    case KIND_REG:
        type = S_IFREG;
        break;
    case KIND_BLOCK:
        type = S_IFBLK;
        break;
    default:
        type = S_IFCHR;
        break;
    }
    return type | (node->perm & 07777);
}

static uint64_t node_size(struct vfsdev_node *node)
{
    switch (node->kind) {
    case KIND_REG:
        return node->buf_len;
    case KIND_BLOCK:
        return node->size;
    default:
        return 0;
    }
}

static const struct file_operations devfs_dir_fops;
static const struct file_operations devfs_null_fops;
static const struct file_operations devfs_zero_fops;
static const struct file_operations devfs_full_fops;
static const struct file_operations devfs_console_fops;
static const struct file_operations devfs_char_fops;
static const struct file_operations devfs_reg_fops;
static const struct file_operations devfs_block_fops;
static const struct file_operations devfs_input_fops;
static const struct file_operations devfs_net_fops;

static const struct file_operations *node_fops(struct vfsdev_node *node)
{
    switch (node->kind) {
    case KIND_DIR:
        return &devfs_dir_fops;
    case KIND_REG:
        return &devfs_reg_fops;
    case KIND_NULL:
        return &devfs_null_fops;
    case KIND_ZERO:
        return &devfs_zero_fops;
    case KIND_FULL:
        return &devfs_full_fops;
    case KIND_CONSOLE:
        return &devfs_console_fops;
    case KIND_BLOCK:
        return &devfs_block_fops;
    case KIND_INPUT:
        return &devfs_input_fops;
    case KIND_NET:
        return &devfs_net_fops;
    default:
        return &devfs_char_fops;
    }
}

static struct inode_operations devfs_inode_ops;

static struct vfs_inode *node_to_inode(struct vfs_super *sb,
                                       struct vfsdev_node *node)
{
    struct vfs_inode *inode = vfs_alloc_inode(sb);
    if (!inode)
        return NULL;
    inode->ino = node->ino;
    inode->mode = node_mode(node);
    inode->uid = node->uid;
    inode->gid = node->gid;
    inode->size = node_size(node);
    inode->nlink = node->kind == KIND_DIR ? 2 : 1;
    inode->rdev = node_rdev(node);
    inode->atime = node->atime;
    inode->mtime = node->mtime;
    inode->ctime = node->ctime;
    inode->i_op = &devfs_inode_ops;
    inode->i_fop = node_fops(node);
    inode->i_private = node;
    return inode;
}

static uint32_t node_dt_type(struct vfsdev_node *node)
{
    switch (node->kind) {
    case KIND_DIR:
        return DT_DIR;
    case KIND_REG:
        return DT_REG;
    case KIND_BLOCK:
        return DT_BLK;
    default:
        return DT_CHR;
    }
}

static struct vfsdev_node *ensure_block_node(const char *name)
{
    struct vfsdev_node *existing = node_find_child(s_dev_node, name);
    if (existing)
        return existing;
    disk_t *disk = NULL;
    uint64_t offset = 0;
    uint64_t size = 0;
    if (vfsdev_get_block(name, &disk, &offset, &size) != 0)
        return NULL;
    struct vfsdev_node *node = node_new(name, KIND_BLOCK, 0660);
    if (!node)
        return NULL;
    node->disk = disk;
    node->offset = offset;
    node->size = size;
    node_attach(s_dev_node, node);
    return node;
}

static void ensure_all_block_nodes(void)
{
    for (uint32_t i = 1; i <= disk_get_count(); i++) {
        disk_t *d = disk_get_by_id(i);
        if (!d)
            continue;
        ensure_block_node(d->name);
        struct vfsdev_partition parts[16];
        int n = vfsdev_list_partitions(d, parts, 16);
        for (int p = 0; p < n; p++)
            ensure_block_node(parts[p].name);
    }
}

static void ensure_input_nodes(void)
{
    for (inout_device_t *dev = inout_device_list(); dev; dev = dev->next) {
        if (!node_find_child(s_input_node, dev->name)) {
            struct vfsdev_node *node = node_new(dev->name, KIND_INPUT, 0644);
            if (node)
                node_attach(s_input_node, node);
        }
    }
}

static void ensure_net_nodes(void)
{
    char names[8][16];
    int n = net_tap_names(names, 8);
    for (int i = 0; i < n; i++) {
        if (!node_find_child(s_net_node, names[i])) {
            struct vfsdev_node *node = node_new(names[i], KIND_NET, 0660);
            if (node) {
                strncpy(node->net_name, names[i], sizeof(node->net_name) - 1);
                node_attach(s_net_node, node);
            }
        }
    }
}

static struct vfsdev_node *find_or_create_child(struct vfsdev_node *parent,
                                                const char *name)
{
    struct vfsdev_node *node = node_find_child(parent, name);
    if (node)
        return node;
    if (parent == s_dev_node) {
        node = ensure_block_node(name);
        if (node)
            return node;
    } else if (parent == s_input_node) {
        ensure_input_nodes();
        return node_find_child(parent, name);
    } else if (parent == s_net_node) {
        ensure_net_nodes();
        return node_find_child(parent, name);
    }
    return NULL;
}

int vfsdev_ensure_dir(const char *path)
{
    if (!path || path[0] != '/')
        return -EINVAL;
    vfs_lock();
    struct vfsdev_node *cur = s_root_node;
    if (!cur) {
        vfs_unlock();
        return -ENODEV;
    }
    const char *p = path;
    int err = 0;
    while (*p) {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        const char *start = p;
        while (*p && *p != '/')
            p++;
        size_t len = (size_t)(p - start);
        if (len == 1 && start[0] == '.')
            continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (cur->parent)
                cur = cur->parent;
            continue;
        }
        char name[64];
        if (len >= sizeof(name)) {
            err = -ENAMETOOLONG;
            break;
        }
        memcpy(name, start, len);
        name[len] = '\0';
        struct vfsdev_node *child = node_find_child(cur, name);
        if (!child) {
            child = node_new(name, KIND_DIR, 0755);
            if (!child) {
                err = -ENOMEM;
                break;
            }
            node_attach(cur, child);
        }
        if (child->kind != KIND_DIR) {
            err = -ENOTDIR;
            break;
        }
        cur = child;
    }
    vfs_unlock();
    return err;
}

static int devfs_lookup(struct vfs_inode *dir, struct vfs_dentry *dentry)
{
    struct vfsdev_node *parent = dir->i_private;
    if (!parent || !dentry->d_name)
        return -ENOTDIR;
    if (!strcmp(dentry->d_name, ".") || !strcmp(dentry->d_name, ".."))
        return -ENOENT;
    struct vfsdev_node *node = find_or_create_child(parent, dentry->d_name);
    if (!node)
        return 0;
    dentry->d_inode = node_to_inode(dir->sb, node);
    return dentry->d_inode ? 0 : -ENOMEM;
}

static int devfs_create_node(struct vfs_dentry *dentry, int kind, vfs_mode_t mode)
{
    struct vfs_inode *pinode = dentry->d_parent->d_inode;
    struct vfsdev_node *parent = pinode->i_private;
    if (node_find_child(parent, dentry->d_name))
        return -EEXIST;
    struct vfsdev_node *node = node_new(dentry->d_name, kind, mode & 07777);
    if (!node)
        return -ENOMEM;
    node->uid = vfs_current_uid();
    node->gid = vfs_current_gid();
    node_attach(parent, node);
    dentry->d_inode = node_to_inode(pinode->sb, node);
    return dentry->d_inode ? 0 : -ENOMEM;
}

static int devfs_create(struct vfs_dentry *dentry, vfs_mode_t mode)
{
    return devfs_create_node(dentry, KIND_REG, mode);
}

static int devfs_mkdir(struct vfs_dentry *dentry, vfs_mode_t mode)
{
    return devfs_create_node(dentry, KIND_DIR, mode);
}

static int devfs_mknod(struct vfs_dentry *dentry, vfs_mode_t mode, vfs_dev_t rdev)
{
    int kind = KIND_CHAR_GENERIC;
    if (S_ISBLK(mode))
        return -ENXIO;
    if (S_ISFIFO(mode))
        return -EOPNOTSUPP;
    int err = devfs_create_node(dentry, kind, mode);
    if (!err) {
        struct vfsdev_node *node = dentry->d_inode->i_private;
        node->rdev = rdev;
        node->kind = KIND_CHAR_GENERIC;
    }
    return err;
}

static int devfs_unlink_node(struct vfs_dentry *dentry, bool want_dir)
{
    struct vfsdev_node *node = dentry->d_inode->i_private;
    bool is_dir = node->kind == KIND_DIR;
    if (want_dir && !is_dir)
        return -ENOTDIR;
    if (!want_dir && is_dir)
        return -EISDIR;
    if (want_dir && node->first_child)
        return -ENOTEMPTY;
    if (node == s_root_node || node == s_dev_node || node == s_mnt_node ||
        node == s_input_node || node == s_net_node)
        return -EBUSY;
    node_detach(node);
    node_free_tree(node);
    return 0;
}

static int devfs_unlink(struct vfs_dentry *dentry)
{
    return devfs_unlink_node(dentry, false);
}

static int devfs_rmdir(struct vfs_dentry *dentry)
{
    return devfs_unlink_node(dentry, true);
}

static int devfs_rename(struct vfs_dentry *old_dentry,
                        struct vfs_dentry *new_dir,
                        struct vfs_dentry *new_dentry)
{
    struct vfsdev_node *node = old_dentry->d_inode->i_private;
    struct vfsdev_node *new_parent = new_dir->d_inode->i_private;
    if (node == s_root_node || node == s_dev_node || node == s_mnt_node ||
        node == s_input_node || node == s_net_node)
        return -EBUSY;
    struct vfsdev_node *existing = node_find_child(new_parent, new_dentry->d_name);
    if (existing && existing != node) {
        if (existing->kind == KIND_DIR && existing->first_child)
            return -ENOTEMPTY;
        node_detach(existing);
        node_free_tree(existing);
    }
    node_detach(node);
    free(node->name);
    node->name = strdup(new_dentry->d_name);
    if (!node->name)
        return -ENOMEM;
    node_attach(new_parent, node);
    node->mtime = vfs_now_sec();
    return 0;
}

static int devfs_getattr(struct vfs_inode *inode, struct vfs_stat *st)
{
    struct vfsdev_node *node = inode->i_private;
    st->mode = inode->mode;
    st->uid = node->uid;
    st->gid = node->gid;
    st->size = node_size(node);
    st->nlink = inode->nlink;
    st->rdev = node_rdev(node);
    st->atime = node->atime;
    st->mtime = node->mtime;
    st->ctime = node->ctime;
    return 0;
}

static int devfs_setattr(struct vfs_dentry *dentry, struct vfs_iattr *attr)
{
    struct vfsdev_node *node = dentry->d_inode->i_private;
    if ((attr->valid & ATTR_SIZE) && node->kind == KIND_REG) {
        uint64_t ns = attr->size;
        if (ns > VFSDEV_REG_MAX)
            return -EFBIG;
        if (ns > node->buf_cap) {
            uint8_t *nb = realloc(node->buf, ns ? ns : 1);
            if (!nb)
                return -ENOMEM;
            memset(nb + node->buf_cap, 0, ns - node->buf_cap);
            node->buf = nb;
            node->buf_cap = ns;
        }
        if (ns > node->buf_len)
            memset(node->buf + node->buf_len, 0, ns - node->buf_len);
        node->buf_len = ns;
    }
    return 0;
}

static struct inode_operations devfs_inode_ops = {
    .lookup = devfs_lookup,
    .create = devfs_create,
    .mkdir = devfs_mkdir,
    .rmdir = devfs_rmdir,
    .unlink = devfs_unlink,
    .rename = devfs_rename,
    .getattr = devfs_getattr,
    .setattr = devfs_setattr,
    .mknod = devfs_mknod,
};

static int devfs_iterate(struct vfs_file *file, void *ctx, vfs_filldir_t cb)
{
    struct vfsdev_node *node = file->f_inode->i_private;
    if (node == s_dev_node)
        ensure_all_block_nodes();
    else if (node == s_input_node)
        ensure_input_nodes();
    else if (node == s_net_node)
        ensure_net_nodes();
    uint64_t pos = 0;
    struct vfsdev_node *dotdot = node->parent ? node->parent : node;
    if (cb(ctx, ".", 1, node->ino, DT_DIR, pos) != 0)
        return 0;
    pos++;
    if (cb(ctx, "..", 2, dotdot->ino, DT_DIR, pos) != 0)
        return 0;
    pos++;
    for (struct vfsdev_node *c = node->first_child; c; c = c->next_sibling) {
        if (cb(ctx, c->name, strlen(c->name), c->ino, node_dt_type(c), pos) != 0)
            return 0;
        pos++;
    }
    return 0;
}

static ssize_t devfs_null_read(struct vfs_file *file, void *buf, size_t count)
{
    (void)file;
    (void)buf;
    (void)count;
    return 0;
}

static ssize_t devfs_null_write(struct vfs_file *file, const void *buf,
                                size_t count)
{
    (void)file;
    (void)buf;
    return (ssize_t)count;
}

static ssize_t devfs_zero_read(struct vfs_file *file, void *buf, size_t count)
{
    (void)file;
    memset(buf, 0, count);
    return (ssize_t)count;
}

static ssize_t devfs_full_read(struct vfs_file *file, void *buf, size_t count)
{
    (void)file;
    memset(buf, 0, count);
    return (ssize_t)count;
}

static ssize_t devfs_full_write(struct vfs_file *file, const void *buf,
                                size_t count)
{
    (void)file;
    (void)buf;
    (void)count;
    return -ENOSPC;
}

static ssize_t devfs_console_write(struct vfs_file *file, const void *buf,
                                   size_t count)
{
    (void)file;
    kprintf(0, "%.*s", (int)count, (const char *)buf);
    return (ssize_t)count;
}

static ssize_t devfs_reg_read(struct vfs_file *file, void *buf, size_t count)
{
    struct vfsdev_node *node = file->f_inode->i_private;
    if (file->f_pos >= node->buf_len)
        return 0;
    uint64_t avail = node->buf_len - file->f_pos;
    if (count > avail)
        count = (size_t)avail;
    memcpy(buf, node->buf + file->f_pos, count);
    file->f_pos += count;
    return (ssize_t)count;
}

static ssize_t devfs_reg_write(struct vfs_file *file, const void *buf,
                               size_t count)
{
    struct vfsdev_node *node = file->f_inode->i_private;
    uint64_t end = file->f_pos + count;
    if (end > VFSDEV_REG_MAX)
        return -ENOSPC;
    if (end > node->buf_cap) {
        uint64_t ncap = node->buf_cap ? node->buf_cap : 256;
        while (ncap < end)
            ncap *= 2;
        uint8_t *nb = realloc(node->buf, ncap);
        if (!nb)
            return -ENOMEM;
        memset(nb + node->buf_cap, 0, ncap - node->buf_cap);
        node->buf = nb;
        node->buf_cap = ncap;
    }
    if (file->f_pos > node->buf_len)
        memset(node->buf + node->buf_len, 0, file->f_pos - node->buf_len);
    memcpy(node->buf + file->f_pos, buf, count);
    file->f_pos = end;
    if (end > node->buf_len)
        node->buf_len = end;
    node->mtime = vfs_now_sec();
    return (ssize_t)count;
}

static ssize_t devfs_block_read(struct vfs_file *file, void *buf, size_t count)
{
    struct vfsdev_node *node = file->f_inode->i_private;
    if (!node->disk)
        return -ENODEV;
    if (file->f_pos >= node->size)
        return 0;
    uint64_t avail = node->size - file->f_pos;
    if (count > avail)
        count = (size_t)avail;
    if (disk_read_bytes(node->disk, node->offset + file->f_pos, count, buf) != 0)
        return -EIO;
    file->f_pos += count;
    return (ssize_t)count;
}

static ssize_t devfs_block_write(struct vfs_file *file, const void *buf,
                                 size_t count)
{
    struct vfsdev_node *node = file->f_inode->i_private;
    if (!node->disk)
        return -ENODEV;
    if (node->disk->read_only)
        return -EROFS;
    if (file->f_pos >= node->size)
        return 0;
    uint64_t avail = node->size - file->f_pos;
    if (count > avail)
        count = (size_t)avail;
    if (disk_write_bytes(node->disk, node->offset + file->f_pos, count, buf) != 0)
        return -EIO;
    file->f_pos += count;
    return (ssize_t)count;
}

static ssize_t devfs_input_read(struct vfs_file *file, void *buf, size_t count)
{
    struct vfs_input_event_rec *recs = buf;
    size_t max_recs = count / sizeof(*recs);
    if (max_recs == 0)
        return -EINVAL;
    size_t n = 0;
    while (n < max_recs) {
        inout_event_t ev;
        if (!inout_pop_event(&ev))
            break;
        recs[n].sec = (int64_t)(ev.timestamp_ns / 1000000000ull);
        recs[n].usec = (int64_t)((ev.timestamp_ns / 1000ull) % 1000000ull);
        recs[n].type = ev.type;
        recs[n].code = ev.code;
        recs[n].value = ev.value;
        n++;
    }
    if (n == 0) {
        if (file->f_flags & O_NONBLOCK)
            return -EAGAIN;
        while (n == 0) {
            inout_event_t ev;
            if (inout_pop_event(&ev)) {
                recs[n].sec = (int64_t)(ev.timestamp_ns / 1000000000ull);
                recs[n].usec = (int64_t)((ev.timestamp_ns / 1000ull) % 1000000ull);
                recs[n].type = ev.type;
                recs[n].code = ev.code;
                recs[n].value = ev.value;
                n++;
                break;
            }
            sched_yield();
        }
    }
    return (ssize_t)(n * sizeof(*recs));
}

static ssize_t devfs_net_read(struct vfs_file *file, void *buf, size_t count)
{
    struct vfsdev_node *node = file->f_inode->i_private;
    for (;;) {
        int r = net_tap_read(node->net_name, buf, count);
        if (r >= 0)
            return r;
        if (r != -EAGAIN)
            return r;
        if (file->f_flags & O_NONBLOCK)
            return -EAGAIN;
        sched_yield();
    }
}

static ssize_t devfs_net_write(struct vfs_file *file, const void *buf,
                               size_t count)
{
    struct vfsdev_node *node = file->f_inode->i_private;
    int r = net_tap_write(node->net_name, buf, count);
    if (r < 0)
        return r;
    return (ssize_t)count;
}

static const struct file_operations devfs_dir_fops = {
    .iterate = devfs_iterate,
};

static const struct file_operations devfs_null_fops = {
    .read = devfs_null_read,
    .write = devfs_null_write,
};

static const struct file_operations devfs_zero_fops = {
    .read = devfs_zero_read,
    .write = devfs_null_write,
};

static const struct file_operations devfs_full_fops = {
    .read = devfs_full_read,
    .write = devfs_full_write,
};

static const struct file_operations devfs_console_fops = {
    .read = devfs_null_read,
    .write = devfs_console_write,
};

static const struct file_operations devfs_char_fops = {
    .read = devfs_null_read,
    .write = devfs_null_write,
};

static const struct file_operations devfs_reg_fops = {
    .read = devfs_reg_read,
    .write = devfs_reg_write,
};

static const struct file_operations devfs_block_fops = {
    .read = devfs_block_read,
    .write = devfs_block_write,
};

static const struct file_operations devfs_input_fops = {
    .read = devfs_input_read,
};

static const struct file_operations devfs_net_fops = {
    .read = devfs_net_read,
    .write = devfs_net_write,
};

static int devfs_statfs(struct vfs_super *sb, struct vfs_statfs *st)
{
    (void)sb;
    st->block_size = 512;
    st->blocks = 0;
    st->blocks_free = 0;
    st->files = 0;
    st->files_free = 0;
    return 0;
}

static void devfs_put_super(struct vfs_super *sb)
{
    node_free_tree(s_root_node);
    s_root_node = NULL;
    s_dev_node = NULL;
    s_mnt_node = NULL;
    s_input_node = NULL;
    s_net_node = NULL;
    (void)sb;
}

static const struct super_operations devfs_super_ops = {
    .statfs = devfs_statfs,
    .put_super = devfs_put_super,
};

static int devfs_mount_fn(struct vfs_mount *mnt, const char *source,
                          const char *options, uint32_t flags)
{
    (void)source;
    (void)options;
    (void)flags;
    s_root_node = node_new("", KIND_DIR, 0755);
    if (!s_root_node)
        return -ENOMEM;
    s_dev_node = node_new("dev", KIND_DIR, 0755);
    s_mnt_node = node_new("mnt", KIND_DIR, 0755);
    if (!s_dev_node || !s_mnt_node)
        return -ENOMEM;
    node_attach(s_root_node, s_dev_node);
    node_attach(s_root_node, s_mnt_node);
    struct vfsdev_node *n = NULL;
    n = node_new("null", KIND_NULL, 0666);
    if (n)
        node_attach(s_dev_node, n);
    n = node_new("zero", KIND_ZERO, 0666);
    if (n)
        node_attach(s_dev_node, n);
    n = node_new("full", KIND_FULL, 0666);
    if (n)
        node_attach(s_dev_node, n);
    n = node_new("console", KIND_CONSOLE, 0666);
    if (n)
        node_attach(s_dev_node, n);
    s_input_node = node_new("input", KIND_DIR, 0755);
    if (s_input_node)
        node_attach(s_dev_node, s_input_node);
    s_net_node = node_new("net", KIND_DIR, 0755);
    if (s_net_node)
        node_attach(s_dev_node, s_net_node);
    mnt->sb->s_op = &devfs_super_ops;
    mnt->sb->s_data = s_root_node;
    mnt->sb->s_root = node_to_inode(mnt->sb, s_root_node);
    if (!mnt->sb->s_root)
        return -ENOMEM;
    return 0;
}

struct vfs_fs_type vfs_fs_devfs_type = {
    .name = "devfs",
    .mount = devfs_mount_fn,
};
