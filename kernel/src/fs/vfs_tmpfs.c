/* Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
 * UltraDesktop - tmpfs: настоящая in-memory файловая система поверх VFS.
 * Данные файлов хранятся в memfd_obj (страницы PMM); каталоги - дерево
 * узлов tmpfs_node. Опции mount: size=<bytes|K|M|G>, nr_inodes=<n>,
 * mode=<octal> (права корня). ENOSPC при превышении size=.
 */
#include <fs/vfs.h>
#include <process/process.h>
#include <mm/malloc.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>

enum tmpfs_kind {
    TK_DIR = 0,
    TK_REG,
    TK_LNK,
    TK_FIFO,
    TK_CHR,
};

struct tmpfs_node {
    char *name;
    struct tmpfs_node *parent;
    struct tmpfs_node *first_child;
    struct tmpfs_node *next; /* сиблинг */
    int kind;
    vfs_mode_t perm; /* без тип-битов */
    vfs_uid_t uid;
    vfs_gid_t gid;
    vfs_dev_t rdev;
    uint64_t ino;
    struct memfd_obj *storage; /* REG/LNK/FIFO/CHR */
    int links;                 /* число dir-записей */
    int inode_views;           /* живых vfs_inode представлений */
    int64_t atime, mtime, ctime;
};

struct tmpfs_sb {
    uint64_t max_pages;    /* лимит размера в страницах */
    uint64_t nr_inodes_opt; /* 0 = не задан */
    uint64_t next_ino;
    struct tmpfs_node *root;
    bool dead; /* put_super уже отработал: inode-view не трогают узлы */
};

struct inode_operations tmpfs_inode_ops;
struct file_operations tmpfs_file_ops;
struct file_operations tmpfs_dir_file_ops;

static uint64_t tmpfs_now(void)
{
    return (uint64_t)vfs_now_sec();
}

static vfs_mode_t kind_type_bits(int kind)
{
    switch (kind) {
    case TK_DIR: return 0040000;
    case TK_REG: return 0100000;
    case TK_LNK: return 0120000;
    case TK_FIFO: return 0010000;
    default: return 0020000;
    }
}

static uint32_t kind_dt(int kind)
{
    switch (kind) {
    case TK_DIR: return DT_DIR;
    case TK_REG: return DT_REG;
    case TK_LNK: return DT_LNK;
    case TK_FIFO: return DT_FIFO;
    default: return DT_CHR;
    }
}

static struct tmpfs_node *node_find(struct tmpfs_node *dir, const char *name)
{
    struct tmpfs_node *c;
    if (!dir || !name)
        return NULL;
    for (c = dir->first_child; c; c = c->next) {
        if (!strcmp(c->name, name))
            return c;
    }
    return NULL;
}

static void node_attach(struct tmpfs_node *parent, struct tmpfs_node *node)
{
    node->parent = parent;
    node->next = parent->first_child;
    parent->first_child = node;
    node->links++;
}

static void node_detach(struct tmpfs_node *node)
{
    struct tmpfs_node *p = node->parent;
    if (p) {
        struct tmpfs_node **pp = &p->first_child;
        while (*pp && *pp != node)
            pp = &(*pp)->next;
        if (*pp)
            *pp = node->next;
    }
    node->parent = NULL;
    node->next = NULL;
    if (node->links > 0)
        node->links--;
}

static void node_free_storage(struct tmpfs_node *node)
{
    if (node->storage) {
        memfd_unref(node->storage);
        node->storage = NULL;
    }
}

static void node_force_free_tree(struct tmpfs_node *node)
{
    struct tmpfs_node *c = node->first_child;
    while (c) {
        struct tmpfs_node *nx = c->next;
        c->next = NULL;
        node_force_free_tree(c);
        c = nx;
    }
    node->first_child = NULL;
    free(node->name);
    node_free_storage(node);
    free(node);
}

/* Освобождение узла, когда на него нет ссылок (dir-записи кончились и
   нет живых inode-представлений). Для каталогов - только пустых. */
static void node_try_free(struct tmpfs_node *node)
{
    if (!node || node->links > 0 || node->inode_views > 0)
        return;
    if (node->kind == TK_DIR && node->first_child)
        return; /* не должно случиться: rmdir требует пустоты */
    free(node->name);
    node_free_storage(node);
    free(node);
}

static struct tmpfs_sb *sb_of(struct vfs_inode *inode)
{
    return inode && inode->sb ? (struct tmpfs_sb *)inode->sb->s_data : NULL;
}

static struct vfs_inode *node_to_inode(struct vfs_super *sb, struct tmpfs_node *node)
{
    struct tmpfs_sb *tsb = (struct tmpfs_sb *)sb->s_data;
    struct vfs_inode *inode = vfs_alloc_inode(sb);
    if (!inode)
        return NULL;
    inode->ino = node->ino;
    inode->mode = kind_type_bits(node->kind) | node->perm;
    inode->uid = node->uid;
    inode->gid = node->gid;
    inode->rdev = node->rdev;
    inode->size = node->storage ? node->storage->size : 0;
    inode->nlink = node->kind == TK_DIR ? 2 : (node->links > 0 ? node->links : 1);
    inode->atime = node->atime;
    inode->mtime = node->mtime;
    inode->ctime = node->ctime;
    inode->i_op = &tmpfs_inode_ops; /* объявлена ниже через extern-ссыли */
    inode->i_fop = node->kind == TK_DIR ? &tmpfs_dir_file_ops : &tmpfs_file_ops;
    inode->i_private = node;
    node->inode_views++;
    (void)tsb;
    return inode;
}

static uint64_t node_used_pages(struct tmpfs_node *node)
{
    uint64_t total = 1; /* сам узел/каталог */
    struct tmpfs_node *c;
    if (node->storage) {
        for (uint32_t i = 0; i < node->storage->npages; i++) {
            if (node->storage->pages[i])
                total++;
        }
    }
    for (c = node->first_child; c; c = c->next)
        total += node_used_pages(c);
    return total;
}

static uint64_t node_count_nodes(struct tmpfs_node *node)
{
    uint64_t total = 1;
    struct tmpfs_node *c;
    for (c = node->first_child; c; c = c->next)
        total += node_count_nodes(c);
    return total;
}

static uint64_t tmpfs_dir_nlink(struct tmpfs_node *node)
{
    uint64_t n = 2;
    struct tmpfs_node *c;
    for (c = node->first_child; c; c = c->next) {
        if (c->kind == TK_DIR)
            n++;
    }
    return n;
}

/* ---------- inode operations ---------- */

static int tmpfs_lookup(struct vfs_inode *dir, struct vfs_dentry *dentry)
{
    struct tmpfs_node *dir_node = (struct tmpfs_node *)dir->i_private;
    struct tmpfs_node *child = node_find(dir_node, dentry->d_name);
    if (!child)
        return -ENOENT;
    dentry->d_inode = node_to_inode(dir->sb, child);
    return dentry->d_inode ? 0 : -ENOMEM;
}

static struct tmpfs_node *make_node(struct vfs_super *sb, struct tmpfs_node *parent,
                                    const char *name, int kind, vfs_mode_t perm,
                                    vfs_dev_t rdev)
{
    struct tmpfs_sb *tsb = (struct tmpfs_sb *)sb->s_data;
    struct tmpfs_node *node = (struct tmpfs_node *)calloc(1, sizeof(*node));
    uint64_t now;
    if (!node)
        return NULL;
    node->name = strdup(name ? name : "");
    if (!node->name) {
        free(node);
        return NULL;
    }
    node->kind = kind;
    node->perm = perm & 07777;
    node->rdev = rdev;
    node->ino = tsb->next_ino++;
    now = tmpfs_now();
    node->atime = node->mtime = node->ctime = (int64_t)now;
    node->parent = parent;
    if (kind != TK_DIR) {
        node->storage = memfd_create_obj(name ? name : "tmpfs");
        if (!node->storage) {
            free(node->name);
            free(node);
            return NULL;
        }
    }
    return node;
}

static int tmpfs_create_common(struct vfs_dentry *dentry, vfs_mode_t mode, int kind,
                               vfs_dev_t rdev)
{
    struct vfs_inode *pinode = dentry->d_parent->d_inode;
    struct tmpfs_node *parent = (struct tmpfs_node *)pinode->i_private;
    struct tmpfs_node *node;
    if (node_find(parent, dentry->d_name))
        return -EEXIST;
    node = make_node(pinode->sb, parent, dentry->d_name, kind, (vfs_mode_t)(mode & 07777),
                     rdev);
    if (!node)
        return -ENOMEM;
    node_attach(parent, node);
    dentry->d_inode = node_to_inode(pinode->sb, node);
    return dentry->d_inode ? 0 : -ENOMEM;
}

static int tmpfs_create(struct vfs_dentry *dentry, vfs_mode_t mode)
{
    return tmpfs_create_common(dentry, mode, TK_REG, 0);
}

static int tmpfs_mkdir_op(struct vfs_dentry *dentry, vfs_mode_t mode)
{
    return tmpfs_create_common(dentry, mode, TK_DIR, 0);
}

static int tmpfs_mknod_op(struct vfs_dentry *dentry, vfs_mode_t mode, vfs_dev_t rdev)
{
    if (S_ISREG(mode))
        return tmpfs_create_common(dentry, mode, TK_REG, rdev);
    if (S_ISFIFO(mode))
        return tmpfs_create_common(dentry, mode, TK_FIFO, rdev);
    if (S_ISCHR(mode) || S_ISBLK(mode))
        return tmpfs_create_common(dentry, mode, TK_CHR, rdev);
    return -EINVAL;
}

static int tmpfs_unlink_op(struct vfs_dentry *dentry)
{
    struct tmpfs_node *node = (struct tmpfs_node *)dentry->d_inode->i_private;
    if (node->kind == TK_DIR)
        return -EISDIR;
    node_detach(node);
    node_try_free(node);
    return 0;
}

static int tmpfs_rmdir_op(struct vfs_dentry *dentry)
{
    struct tmpfs_node *node = (struct tmpfs_node *)dentry->d_inode->i_private;
    if (node->kind != TK_DIR)
        return -ENOTDIR;
    if (node->first_child || node->links > 1)
        return -ENOTEMPTY;
    node_detach(node);
    node_try_free(node);
    return 0;
}

static int tmpfs_rename_op(struct vfs_dentry *old_dentry, struct vfs_dentry *new_dir,
                           struct vfs_dentry *new_dentry)
{
    struct tmpfs_node *node = (struct tmpfs_node *)old_dentry->d_inode->i_private;
    struct tmpfs_node *new_parent = (struct tmpfs_node *)new_dir->d_inode->i_private;
    struct tmpfs_node *existing = node_find(new_parent, new_dentry->d_name);
    if (existing == node)
        return 0;
    if (existing) {
        if (node->kind != existing->kind)
            return node->kind == TK_DIR ? -ENOTDIR : -EISDIR;
        if (existing->kind == TK_DIR && existing->first_child)
            return -ENOTEMPTY;
        node_detach(existing);
        node_try_free(existing);
    }
    node_detach(node);
    free(node->name);
    node->name = strdup(new_dentry->d_name);
    if (!node->name)
        return -ENOMEM;
    node_attach(new_parent, node);
    node->mtime = (int64_t)tmpfs_now();
    return 0;
}

static int tmpfs_link_op(struct vfs_dentry *old_dentry, struct vfs_dentry *new_dentry)
{
    struct tmpfs_node *node = (struct tmpfs_node *)old_dentry->d_inode->i_private;
    struct vfs_inode *pinode = new_dentry->d_parent->d_inode;
    struct tmpfs_node *parent = (struct tmpfs_node *)pinode->i_private;
    struct tmpfs_node *copy;
    if (node->kind == TK_DIR)
        return -EPERM;
    if (node_find(parent, new_dentry->d_name))
        return -EEXIST;
    copy = (struct tmpfs_node *)calloc(1, sizeof(*copy));
    if (!copy)
        return -ENOMEM;
    *copy = *node;
    copy->name = strdup(new_dentry->d_name);
    if (!copy->name) {
        free(copy);
        return -ENOMEM;
    }
    copy->parent = NULL;
    copy->first_child = NULL;
    copy->next = NULL;
    copy->inode_views = 0;
    copy->links = 0;
    if (node->storage)
        memfd_ref(node->storage);
    node_attach(parent, copy);
    /* второе имя указывает на тот же inode-объект при следующем lookup:
       для простоты делаем копию узла с общим storage и тем же ino. */
    new_dentry->d_inode = node_to_inode(pinode->sb, copy);
    return new_dentry->d_inode ? 0 : -ENOMEM;
}

static int tmpfs_symlink_op(const char *target, struct vfs_dentry *dentry)
{
    struct vfs_inode *pinode = dentry->d_parent->d_inode;
    struct tmpfs_node *parent = (struct tmpfs_node *)pinode->i_private;
    struct tmpfs_node *node;
    int64_t w;
    if (node_find(parent, dentry->d_name))
        return -EEXIST;
    node = make_node(pinode->sb, parent, dentry->d_name, TK_LNK, 0777, 0);
    if (!node)
        return -ENOMEM;
    w = memfd_pwrite_obj(node->storage, target, strlen(target), 0);
    if (w < 0) {
        free(node->name);
        node_free_storage(node);
        free(node);
        return (int)w;
    }
    node_attach(parent, node);
    dentry->d_inode = node_to_inode(pinode->sb, node);
    return dentry->d_inode ? 0 : -ENOMEM;
}

static int tmpfs_readlink_op(struct vfs_inode *inode, char *buf, size_t size)
{
    struct tmpfs_node *node = (struct tmpfs_node *)inode->i_private;
    int64_t n;
    if (!node->storage)
        return -EINVAL;
    n = memfd_pread_obj(node->storage, buf, size, 0);
    return n < 0 ? (int)n : (int)n;
}

static int tmpfs_getattr_op(struct vfs_inode *inode, struct vfs_stat *st)
{
    struct tmpfs_node *node = (struct tmpfs_node *)inode->i_private;
    memset(st, 0, sizeof(*st));
    st->dev = inode->sb ? inode->sb->dev : 0;
    st->ino = node->ino;
    st->mode = kind_type_bits(node->kind) | node->perm;
    st->nlink = node->kind == TK_DIR ? (uint32_t)tmpfs_dir_nlink(node)
                                     : (uint32_t)(node->links > 0 ? node->links : 1);
    st->uid = node->uid;
    st->gid = node->gid;
    st->rdev = node->rdev;
    st->size = node->kind == TK_DIR ? 4096 : (node->storage ? node->storage->size : 0);
    st->atime = node->atime;
    st->mtime = node->mtime;
    st->ctime = node->ctime;
    return 0;
}

static int tmpfs_setattr_op(struct vfs_dentry *dentry, struct vfs_iattr *attr)
{
    struct tmpfs_node *node = (struct tmpfs_node *)dentry->d_inode->i_private;
    struct tmpfs_sb *tsb = sb_of(dentry->d_inode);
    if (attr->valid & ATTR_MODE)
        node->perm = (vfs_mode_t)(attr->mode & 07777);
    if (attr->valid & ATTR_UID)
        node->uid = attr->uid;
    if (attr->valid & ATTR_GID)
        node->gid = attr->gid;
    if (attr->valid & ATTR_SIZE) {
        uint64_t ns = attr->size;
        if (!node->storage)
            return -EINVAL;
        if (tsb && tsb->max_pages != UINT64_MAX && ns > 0) {
            uint64_t used = tsb->root ? node_used_pages(tsb->root) : 0;
            uint64_t cur_pages = (node->storage->size + 4095) / 4096;
            uint64_t new_pages = (ns + 4095) / 4096;
            if (new_pages > cur_pages && used + (new_pages - cur_pages) > tsb->max_pages)
                return -ENOSPC;
        }
        {
            int r = memfd_truncate_obj(node->storage, ns);
            if (r < 0)
                return r;
        }
    }
    if (attr->valid & ATTR_ATIME)
        node->atime = attr->atime;
    if (attr->valid & ATTR_MTIME)
        node->mtime = attr->mtime;
    node->ctime = (int64_t)tmpfs_now();
    return 0;
}

static void tmpfs_destroy_inode(struct vfs_inode *inode)
{
    struct tmpfs_sb *tsb = sb_of(inode);
    struct tmpfs_node *node = (struct tmpfs_node *)inode->i_private;
    if (!tsb || tsb->dead || !node)
        return;
    if (node->inode_views > 0)
        node->inode_views--;
    node_try_free(node);
}

struct inode_operations tmpfs_inode_ops = {
    .lookup = tmpfs_lookup,
    .create = tmpfs_create,
    .mkdir = tmpfs_mkdir_op,
    .rmdir = tmpfs_rmdir_op,
    .unlink = tmpfs_unlink_op,
    .rename = tmpfs_rename_op,
    .symlink = tmpfs_symlink_op,
    .link = tmpfs_link_op,
    .mknod = tmpfs_mknod_op,
    .readlink = tmpfs_readlink_op,
    .getattr = tmpfs_getattr_op,
    .setattr = tmpfs_setattr_op,
    .destroy_inode = tmpfs_destroy_inode,
};

/* ---------- file operations ---------- */

static ssize_t tmpfs_read(struct vfs_file *file, void *buf, size_t count)
{
    struct tmpfs_node *node = (struct tmpfs_node *)file->f_inode->i_private;
    int64_t r;
    if (!node->storage)
        return -EINVAL;
    r = memfd_pread_obj(node->storage, buf, count, file->f_pos);
    if (r > 0) {
        file->f_pos += (uint64_t)r;
        node->atime = (int64_t)tmpfs_now();
    }
    return (ssize_t)r;
}

static ssize_t tmpfs_write(struct vfs_file *file, const void *buf, size_t count)
{
    struct tmpfs_node *node = (struct tmpfs_node *)file->f_inode->i_private;
    struct tmpfs_sb *tsb = sb_of(file->f_inode);
    int64_t r;
    if (!node->storage)
        return -EINVAL;
    if (node->kind != TK_REG && node->kind != TK_FIFO && node->kind != TK_CHR)
        return -EINVAL;
    if (tsb && tsb->max_pages != UINT64_MAX && tsb->root) {
        uint64_t used = node_used_pages(tsb->root);
        uint64_t end = file->f_pos + count;
        uint64_t cur_pages = (node->storage->size + 4095) / 4096;
        uint64_t end_pages = (end + 4095) / 4096;
        if (end_pages > cur_pages && used + (end_pages - cur_pages) > tsb->max_pages) {
            uint64_t allowed_pages = tsb->max_pages > used ? tsb->max_pages - used : 0;
            uint64_t allowed_end = node->storage->size + allowed_pages * 4096;
            if (file->f_pos >= allowed_end)
                return -ENOSPC;
            count = (size_t)(allowed_end - file->f_pos);
        }
    }
    r = memfd_pwrite_obj(node->storage, buf, count, file->f_pos);
    if (r > 0) {
        file->f_pos += (uint64_t)r;
        node->mtime = node->ctime = (int64_t)tmpfs_now();
    }
    return (ssize_t)r;
}

static int tmpfs_fsync(struct vfs_file *file)
{
    (void)file;
    return 0;
}

struct file_operations tmpfs_file_ops = {
    .read = tmpfs_read,
    .write = tmpfs_write,
    .fsync = tmpfs_fsync,
};

static int tmpfs_iterate(struct vfs_file *file, void *ctx, vfs_filldir_t cb)
{
    struct tmpfs_node *node = (struct tmpfs_node *)file->f_inode->i_private;
    struct tmpfs_node *dotdot = node->parent ? node->parent : node;
    uint64_t pos = 0;
    struct tmpfs_node *c;
    if (cb(ctx, ".", 1, node->ino, DT_DIR, pos) != 0)
        return 0;
    pos++;
    if (cb(ctx, "..", 2, dotdot->ino, DT_DIR, pos) != 0)
        return 0;
    pos++;
    for (c = node->first_child; c; c = c->next) {
        if (cb(ctx, c->name, (unsigned int)strlen(c->name), c->ino, kind_dt(c->kind),
               pos) != 0)
            return 0;
        pos++;
    }
    return 0;
}

struct file_operations tmpfs_dir_file_ops = {
    .iterate = tmpfs_iterate,
};

/* ---------- super operations ---------- */

static int tmpfs_statfs(struct vfs_super *sb, struct vfs_statfs *st)
{
    struct tmpfs_sb *tsb = (struct tmpfs_sb *)sb->s_data;
    uint64_t used = 0, nodes = 0;
    memset(st, 0, sizeof(*st));
    if (tsb && tsb->root) {
        used = node_used_pages(tsb->root);
        nodes = node_count_nodes(tsb->root);
    }
    st->block_size = 4096;
    st->blocks = tsb && tsb->max_pages != UINT64_MAX ? tsb->max_pages : used + (1ull << 20);
    st->blocks_free = st->blocks > used ? st->blocks - used : 0;
    st->files = tsb && tsb->nr_inodes_opt ? tsb->nr_inodes_opt
                                          : (st->blocks ? st->blocks : (1ull << 20));
    st->files_free = st->files > nodes ? st->files - nodes : 0;
    strcpy(st->fstype, sb->fs_type && sb->fs_type->name ? sb->fs_type->name : "tmpfs");
    return 0;
}

static int tmpfs_sync_fs(struct vfs_super *sb)
{
    (void)sb;
    return 0;
}

static void tmpfs_put_super(struct vfs_super *sb)
{
    struct tmpfs_sb *tsb = (struct tmpfs_sb *)sb->s_data;
    if (!tsb)
        return;
    tsb->dead = true;
    sb->s_data = NULL;
    if (tsb->root)
        node_force_free_tree(tsb->root);
    free(tsb);
}

static struct super_operations tmpfs_super_ops = {
    .statfs = tmpfs_statfs,
    .sync_fs = tmpfs_sync_fs,
    .put_super = tmpfs_put_super,
};

/* ---------- mount ---------- */

static uint64_t parse_size_opt(const char *s, size_t len)
{
    uint64_t v = 0;
    size_t i = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (uint64_t)(s[i] - '0');
        i++;
    }
    if (i < len) {
        char c = s[i];
        if (c == 'K' || c == 'k')
            v <<= 10;
        else if (c == 'M' || c == 'm')
            v <<= 20;
        else if (c == 'G' || c == 'g')
            v <<= 30;
    }
    return v;
}

static uint64_t parse_num_opt(const char *s, size_t len)
{
    uint64_t v = 0;
    size_t i = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (uint64_t)(s[i] - '0');
        i++;
    }
    return v;
}

static unsigned parse_octal_opt(const char *s, size_t len, unsigned dflt)
{
    unsigned v = 0;
    bool any = false;
    size_t i = 0;
    while (i < len && s[i] >= '0' && s[i] <= '7') {
        v = v * 8 + (unsigned)(s[i] - '0');
        any = true;
        i++;
    }
    return any ? v : dflt;
}

static int tmpfs_mount_fn(struct vfs_mount *mnt, const char *source,
                          const char *options, uint32_t flags)
{
    struct tmpfs_sb *tsb;
    uint64_t size_bytes = 0;
    uint64_t nr_inodes = 0;
    unsigned root_mode = 0755;
    struct vfs_super *sb = mnt->sb;
    (void)source;
    (void)flags;
    if (options) {
        const char *p = options;
        while (*p) {
            const char *eq = strchr(p, '=');
            const char *end = strchr(p, ',');
            size_t klen, vlen;
            if (!end)
                end = p + strlen(p);
            if (!eq || eq > end) {
                p = end + (*end == ',');
                continue;
            }
            klen = (size_t)(eq - p);
            vlen = (size_t)(end - (eq + 1));
            if (klen == 4 && !strncmp(p, "size", 4))
                size_bytes = parse_size_opt(eq + 1, vlen);
            else if (klen == 9 && !strncmp(p, "nr_inodes", 9))
                nr_inodes = parse_num_opt(eq + 1, vlen);
            else if (klen == 4 && !strncmp(p, "mode", 4))
                root_mode = parse_octal_opt(eq + 1, vlen, root_mode);
            p = end + (*end == ',');
        }
    }
    tsb = (struct tmpfs_sb *)calloc(1, sizeof(*tsb));
    if (!tsb)
        return -ENOMEM;
    tsb->next_ino = 2;
    tsb->nr_inodes_opt = nr_inodes;
    if (size_bytes)
        tsb->max_pages = (size_bytes + 4095) / 4096;
    else
        tsb->max_pages = UINT64_MAX;
    sb->s_op = &tmpfs_super_ops;
    sb->s_data = tsb;
    tsb->root = make_node(sb, NULL, "", TK_DIR, (vfs_mode_t)root_mode, 0);
    if (!tsb->root) {
        free(tsb);
        return -ENOMEM;
    }
    tsb->root->ino = 1;
    tsb->root->links = 1;
    sb->s_root = node_to_inode(sb, tsb->root);
    if (!sb->s_root) {
        node_force_free_tree(tsb->root);
        free(tsb);
        return -ENOMEM;
    }
    return 0;
}

struct vfs_fs_type vfs_fs_tmpfs_type = {
    .name = "tmpfs",
    .mount = tmpfs_mount_fn,
};

struct vfs_fs_type vfs_fs_ramfs_type = {
    .name = "ramfs",
    .mount = tmpfs_mount_fn,
};
