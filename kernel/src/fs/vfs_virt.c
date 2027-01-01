/* Ядро виртуальных деревьев /proc и /sys (только чтение).
 *
 * Дерево статических узлов строится регистрацией (vfs_virt_file/link/dir).
 * Каталог может быть динамическим: его list() вызывается при readdir (режим
 * перечисления) и при lookup (режим поиска имени). Динамические узлы создаются
 * на каждый lookup и освобождаются вместе с inode (destroy_inode).
 *
 * Монтирование: типы "proc" и "sysfs", оба строятся из своих корней. */

#include <fs/vfs.h>
#include <fs/vfs_virt.h>
#include <mm/malloc.h>
#include <stb.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <stddef.h>

#define VIRT_NAME_MAX 64
#define VIRT_OUT_MAX_TMP 512

struct vfs_virt_node {
    char name[VIRT_NAME_MAX];
    int kind; /* VIRT_K_* */
    vfs_mode_t mode;
    vfs_virt_gen_fn gen;
    vfs_virt_link_fn link;
    vfs_virt_list_fn list;
    void *ctx;
    struct vfs_virt_node *children;
    struct vfs_virt_node *next;
    int dynamic; /* 1 - выделен на lookup, освобождается в destroy_inode */
};

#define VIRT_K_DIR  0
#define VIRT_K_FILE 1
#define VIRT_K_LINK 2

struct vfs_virt_out {
    char *buf;
    size_t len;
    size_t cap;
};

struct vfs_virt_lister {
    int lookup;
    const char *want;
    struct vfs_virt_node *found;
    vfs_filldir_t cb;
    void *cbctx;
    uint64_t pos;
    int stop;
    vfs_ino_t dir_ino;
};

static struct vfs_virt_node s_roots[2];
static int s_roots_ready;

static void roots_init(void)
{
    if (s_roots_ready)
        return;
    s_roots_ready = 1;
    for (int i = 0; i < 2; i++) {
        s_roots[i].kind = VIRT_K_DIR;
        s_roots[i].mode = S_IFDIR | 0555;
    }
}

static struct vfs_virt_node *child_find(struct vfs_virt_node *d, const char *name)
{
    for (struct vfs_virt_node *c = d->children; c; c = c->next)
        if (strcmp(c->name, name) == 0)
            return c;
    return NULL;
}

static vfs_ino_t ino_of(vfs_ino_t parent, const char *name)
{
    uint64_t h = 1469598103934665603ULL ^ (uint64_t)parent;
    for (const char *c = name; *c; c++) {
        h ^= (uint8_t)*c;
        h *= 1099511628211ULL;
    }
    return (vfs_ino_t)((h & 0x7FFFFFFFFFFFULL) | 1);
}

static unsigned int dt_of(const struct vfs_virt_node *n)
{
    switch (n->kind) {
    case VIRT_K_DIR:
        return DT_DIR;
    case VIRT_K_LINK:
        return DT_LNK;
    default:
        return DT_REG;
    }
}

/* Находит или создаёт статический каталог name внутри d. */
static struct vfs_virt_node *dir_ensure(struct vfs_virt_node *d, const char *name)
{
    struct vfs_virt_node *c = child_find(d, name);
    if (c)
        return c;
    c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    strncpy(c->name, name, VIRT_NAME_MAX - 1);
    c->kind = VIRT_K_DIR;
    c->mode = S_IFDIR | 0555;
    c->next = d->children;
    d->children = c;
    return c;
}

/* Разбирает путь "a/b/leaf": создаёт промежуточные каталоги, возвращает родителя. */
static struct vfs_virt_node *path_parent(int fs, const char *path, char *leaf, size_t leaf_sz)
{
    char tmp[256];
    char *p, *slash, *comp;
    struct vfs_virt_node *d;
    roots_init();
    leaf[0] = '\0';
    if (fs != VIRT_FS_PROC && fs != VIRT_FS_SYS)
        return NULL;
    if (!path || strlen(path) >= sizeof(tmp))
        return NULL;
    strcpy(tmp, path);
    p = tmp;
    while (*p == '/')
        p++;
    if (!*p)
        return NULL;
    slash = strrchr(p, '/');
    if (slash) {
        strncpy(leaf, slash + 1, leaf_sz - 1);
        leaf[leaf_sz - 1] = '\0';
        *slash = '\0';
    } else {
        strncpy(leaf, p, leaf_sz - 1);
        leaf[leaf_sz - 1] = '\0';
        p[0] = '\0';
    }
    d = &s_roots[fs];
    comp = p;
    while (*comp) {
        char *next = (char *)strchr(comp, '/');
        struct vfs_virt_node *c;
        if (next)
            *next = '\0';
        if (comp[0] && strcmp(comp, ".") != 0) {
            c = dir_ensure(d, comp);
            if (!c || c->kind != VIRT_K_DIR)
                return NULL;
            d = c;
        }
        if (!next)
            break;
        comp = next + 1;
    }
    return d;
}

static struct vfs_virt_node *node_new_in(struct vfs_virt_node *parent, const char *leaf)
{
    struct vfs_virt_node *n = child_find(parent, leaf);
    if (n)
        return n;
    n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    strncpy(n->name, leaf, VIRT_NAME_MAX - 1);
    n->next = parent->children;
    parent->children = n;
    return n;
}

int vfs_virt_file(int fs, const char *path, vfs_virt_gen_fn gen, void *ctx)
{
    char leaf[VIRT_NAME_MAX];
    struct vfs_virt_node *parent = path_parent(fs, path, leaf, sizeof(leaf));
    struct vfs_virt_node *n;
    if (!parent || !leaf[0])
        return -EINVAL;
    n = node_new_in(parent, leaf);
    if (!n)
        return -ENOMEM;
    if (n->kind == VIRT_K_DIR && n->children)
        return -EEXIST;
    n->kind = VIRT_K_FILE;
    n->mode = S_IFREG | 0444;
    n->gen = gen;
    n->link = NULL;
    n->list = NULL;
    n->ctx = ctx;
    return 0;
}

int vfs_virt_link(int fs, const char *path, vfs_virt_link_fn fn, void *ctx)
{
    char leaf[VIRT_NAME_MAX];
    struct vfs_virt_node *parent = path_parent(fs, path, leaf, sizeof(leaf));
    struct vfs_virt_node *n;
    if (!parent || !leaf[0])
        return -EINVAL;
    n = node_new_in(parent, leaf);
    if (!n)
        return -ENOMEM;
    if (n->kind == VIRT_K_DIR && n->children)
        return -EEXIST;
    n->kind = VIRT_K_LINK;
    n->mode = S_IFLNK | 0777;
    n->gen = NULL;
    n->link = fn;
    n->list = NULL;
    n->ctx = ctx;
    return 0;
}

int vfs_virt_dir(int fs, const char *path, vfs_virt_list_fn list, void *ctx)
{
    char leaf[VIRT_NAME_MAX];
    struct vfs_virt_node *parent = path_parent(fs, path, leaf, sizeof(leaf));
    struct vfs_virt_node *n;
    if (!parent) {
        /* корень ФС ("" или "/"): только динамический список */
        if (path && (path[0] == '\0' || strcmp(path, "/") == 0) &&
            (fs == VIRT_FS_PROC || fs == VIRT_FS_SYS)) {
            roots_init();
            s_roots[fs].list = list;
            s_roots[fs].ctx = ctx;
            return 0;
        }
        return -EINVAL;
    }
    if (!leaf[0])
        return -EINVAL;
    n = dir_ensure(parent, leaf);
    if (!n)
        return -ENOMEM;
    if (n->kind != VIRT_K_DIR)
        return -EEXIST;
    n->mode = S_IFDIR | 0555;
    n->list = list;
    n->ctx = ctx;
    return 0;
}

/* ---------- вывод ---------- */

static void out_reserve(struct vfs_virt_out *o, size_t extra)
{
    if (o->len + extra + 1 <= o->cap)
        return;
    size_t nc = o->cap ? o->cap : 256;
    char *nb;
    while (o->len + extra + 1 > nc)
        nc *= 2;
    nb = (char *)realloc(o->buf, nc);
    if (!nb)
        return;
    o->buf = nb;
    o->cap = nc;
}

void vfs_virt_puts(struct vfs_virt_out *o, const char *s)
{
    size_t n = strlen(s);
    out_reserve(o, n);
    if (o->len + n + 1 > o->cap)
        return;
    memcpy(o->buf + o->len, s, n);
    o->len += n;
    o->buf[o->len] = '\0';
}

void vfs_virt_write(struct vfs_virt_out *o, const void *data, size_t n)
{
    out_reserve(o, n);
    if (o->len + n + 1 > o->cap)
        return;
    memcpy(o->buf + o->len, data, n);
    o->len += n;
    o->buf[o->len] = '\0';
}

void vfs_virt_printf(struct vfs_virt_out *o, const char *fmt, ...)
{
    char tmp[VIRT_OUT_MAX_TMP];
    va_list ap;
    va_start(ap, fmt);
    stbsp_vsnprintf(tmp, (int)sizeof(tmp), fmt, ap);
    va_end(ap);
    vfs_virt_puts(o, tmp);
}

/* ---------- перечисление ---------- */

static void lister_emit(struct vfs_virt_lister *l, const char *name, struct vfs_virt_node *tmpl)
{
    if (l->lookup) {
        if (l->found || strcmp(name, l->want) != 0)
            return;
        struct vfs_virt_node *n = calloc(1, sizeof(*n));
        if (!n)
            return;
        strncpy(n->name, name, VIRT_NAME_MAX - 1);
        n->kind = tmpl->kind;
        n->mode = tmpl->mode;
        n->gen = tmpl->gen;
        n->link = tmpl->link;
        n->list = tmpl->list;
        n->ctx = tmpl->ctx;
        n->dynamic = 1;
        l->found = n;
        return;
    }
    if (l->stop)
        return;
    if (l->cb(l->cbctx, name, (unsigned int)strlen(name), ino_of(l->dir_ino, name),
              dt_of(tmpl), l->pos) != 0) {
        l->stop = 1;
        return;
    }
    l->pos++;
}

void vfs_virt_emit_file(struct vfs_virt_lister *l, const char *name, vfs_virt_gen_fn gen, void *ctx)
{
    struct vfs_virt_node t;
    memset(&t, 0, sizeof(t));
    t.kind = VIRT_K_FILE;
    t.mode = S_IFREG | 0444;
    t.gen = gen;
    t.ctx = ctx;
    lister_emit(l, name, &t);
}

void vfs_virt_emit_link(struct vfs_virt_lister *l, const char *name, vfs_virt_link_fn fn, void *ctx)
{
    struct vfs_virt_node t;
    memset(&t, 0, sizeof(t));
    t.kind = VIRT_K_LINK;
    t.mode = S_IFLNK | 0777;
    t.link = fn;
    t.ctx = ctx;
    lister_emit(l, name, &t);
}

void vfs_virt_emit_dir(struct vfs_virt_lister *l, const char *name, vfs_virt_list_fn list, void *ctx)
{
    struct vfs_virt_node t;
    memset(&t, 0, sizeof(t));
    t.kind = VIRT_K_DIR;
    t.mode = S_IFDIR | 0555;
    t.list = list;
    t.ctx = ctx;
    lister_emit(l, name, &t);
}

/* ---------- inode / file / dir операции ---------- */

static struct vfs_inode *virt_inode(struct vfs_super *sb, struct vfs_virt_node *n, vfs_ino_t ino);

static int virt_lookup(struct vfs_inode *dir, struct vfs_dentry *dentry)
{
    struct vfs_virt_node *d = (struct vfs_virt_node *)dir->i_private;
    const char *name = dentry->d_name;
    struct vfs_virt_node *c = child_find(d, name);
    if (c) {
        dentry->d_inode = virt_inode(dir->sb, c, ino_of(dir->ino, name));
        return dentry->d_inode ? 0 : -ENOMEM;
    }
    if (d->list) {
        struct vfs_virt_lister l;
        memset(&l, 0, sizeof(l));
        l.lookup = 1;
        l.want = name;
        d->list(&l, d->ctx);
        if (l.found) {
            dentry->d_inode = virt_inode(dir->sb, l.found, ino_of(dir->ino, name));
            if (!dentry->d_inode) {
                free(l.found);
                return -ENOMEM;
            }
            return 0;
        }
    }
    return -ENOENT;
}

static int virt_iterate(struct vfs_file *file, void *ctx, vfs_filldir_t cb)
{
    struct vfs_virt_node *d = (struct vfs_virt_node *)file->f_inode->i_private;
    vfs_ino_t dino = file->f_inode->ino;
    uint64_t pos = 0;
    if (cb(ctx, ".", 1, dino, DT_DIR, pos) != 0)
        return 0;
    pos++;
    if (cb(ctx, "..", 2, dino, DT_DIR, pos) != 0)
        return 0;
    pos++;
    for (struct vfs_virt_node *c = d->children; c; c = c->next) {
        if (cb(ctx, c->name, (unsigned int)strlen(c->name), ino_of(dino, c->name),
               dt_of(c), pos) != 0)
            return 0;
        pos++;
    }
    if (d->list) {
        struct vfs_virt_lister l;
        memset(&l, 0, sizeof(l));
        l.cb = cb;
        l.cbctx = ctx;
        l.pos = pos;
        l.dir_ino = dino;
        d->list(&l, d->ctx);
    }
    return 0;
}

static int virt_open(struct vfs_inode *inode, struct vfs_file *file)
{
    struct vfs_virt_node *n = (struct vfs_virt_node *)inode->i_private;
    struct vfs_virt_out *o = calloc(1, sizeof(*o));
    if (!o)
        return -ENOMEM;
    if (n->gen)
        n->gen(o, n->ctx);
    if (!o->buf)
        vfs_virt_puts(o, "");
    file->f_private = o;
    return 0;
}

static int virt_release(struct vfs_file *file)
{
    struct vfs_virt_out *o = (struct vfs_virt_out *)file->f_private;
    if (o) {
        free(o->buf);
        free(o);
        file->f_private = NULL;
    }
    return 0;
}

static ssize_t virt_read(struct vfs_file *file, void *buf, size_t count)
{
    struct vfs_virt_out *o = (struct vfs_virt_out *)file->f_private;
    size_t n;
    if (!o)
        return -EIO;
    if (file->f_pos >= o->len)
        return 0;
    n = o->len - (size_t)file->f_pos;
    if (n > count)
        n = count;
    memcpy(buf, o->buf + file->f_pos, n);
    file->f_pos += n;
    return (ssize_t)n;
}

static int virt_readlink(struct vfs_inode *inode, char *buf, size_t size)
{
    struct vfs_virt_node *n = (struct vfs_virt_node *)inode->i_private;
    if (n->kind != VIRT_K_LINK || !n->link)
        return -EINVAL;
    return n->link(buf, size, n->ctx);
}

static int virt_getattr(struct vfs_inode *inode, struct vfs_stat *st)
{
    memset(st, 0, sizeof(*st));
    st->dev = inode->sb ? inode->sb->dev : 0;
    st->ino = inode->ino;
    st->mode = inode->mode;
    st->nlink = inode->nlink;
    st->atime = inode->atime;
    st->mtime = inode->mtime;
    st->ctime = inode->ctime;
    return 0;
}

static void virt_destroy_inode(struct vfs_inode *inode)
{
    struct vfs_virt_node *n = (struct vfs_virt_node *)inode->i_private;
    if (n && n->dynamic) {
        free(n);
        inode->i_private = NULL;
    }
}

static int virt_ro_dentry(struct vfs_dentry *d)
{
    (void)d;
    return -EROFS;
}

static int virt_ro_mkdir(struct vfs_dentry *d, vfs_mode_t m)
{
    (void)d;
    (void)m;
    return -EROFS;
}

static int virt_setattr(struct vfs_dentry *d, struct vfs_iattr *a)
{
    (void)d;
    (void)a;
    return -EROFS;
}

static struct inode_operations virt_iops = {
    .lookup = virt_lookup,
    .create = virt_ro_mkdir,
    .mkdir = virt_ro_mkdir,
    .rmdir = virt_ro_dentry,
    .unlink = virt_ro_dentry,
    .getattr = virt_getattr,
    .setattr = virt_setattr,
    .readlink = virt_readlink,
    .destroy_inode = virt_destroy_inode,
};

static struct file_operations virt_dir_fops = {
    .iterate = virt_iterate,
};

static struct file_operations virt_file_fops = {
    .open = virt_open,
    .release = virt_release,
    .read = virt_read,
};

static int virt_statfs(struct vfs_super *sb, struct vfs_statfs *st)
{
    memset(st, 0, sizeof(*st));
    st->block_size = 4096;
    strncpy(st->fstype, sb->s_data == (void *)(uintptr_t)VIRT_FS_SYS ? "sysfs" : "proc",
            sizeof(st->fstype) - 1);
    return 0;
}

static struct super_operations virt_super_ops = {
    .statfs = virt_statfs,
};

static struct vfs_inode *virt_inode(struct vfs_super *sb, struct vfs_virt_node *n, vfs_ino_t ino)
{
    struct vfs_inode *inode = vfs_alloc_inode(sb);
    if (!inode)
        return NULL;
    inode->ino = ino;
    inode->mode = n->mode;
    inode->uid = 0;
    inode->gid = 0;
    inode->size = 0;
    inode->nlink = (n->kind == VIRT_K_DIR) ? 2 : 1;
    inode->i_op = &virt_iops;
    if (n->kind == VIRT_K_DIR)
        inode->i_fop = &virt_dir_fops;
    else if (n->kind == VIRT_K_FILE)
        inode->i_fop = &virt_file_fops;
    else
        inode->i_fop = NULL;
    inode->i_private = n;
    return inode;
}

static int virt_mount_fs(struct vfs_mount *mnt, int fs)
{
    struct vfs_super *sb = mnt->sb;
    roots_init();
    sb->s_op = &virt_super_ops;
    sb->s_data = (void *)(uintptr_t)fs;
    sb->s_root = virt_inode(sb, &s_roots[fs], fs == VIRT_FS_SYS ? 2 : 1);
    return sb->s_root ? 0 : -ENOMEM;
}

static int proc_mount_fn(struct vfs_mount *mnt, const char *source, const char *options,
                         uint32_t flags)
{
    (void)source;
    (void)options;
    (void)flags;
    return virt_mount_fs(mnt, VIRT_FS_PROC);
}

static int sysfs_mount_fn(struct vfs_mount *mnt, const char *source, const char *options,
                          uint32_t flags)
{
    (void)source;
    (void)options;
    (void)flags;
    return virt_mount_fs(mnt, VIRT_FS_SYS);
}

struct vfs_fs_type vfs_fs_proc_type = {
    .name = "proc",
    .mount = proc_mount_fn,
};

struct vfs_fs_type vfs_fs_sysfs_type = {
    .name = "sysfs",
    .mount = sysfs_mount_fn,
};

void vfs_virt_init(void)
{
    roots_init();
    vfs_procfs_register();
    vfs_sysfs_register();
}
