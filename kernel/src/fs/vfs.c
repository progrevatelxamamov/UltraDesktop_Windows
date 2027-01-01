#include <fs/vfs.h>
#include <fs/vfs_virt.h>
#include <fs/vfsdev.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <kpcontrol.h>
#include <scheduler/scheduler.h>
#include <services/globaltimeservice.h>
#include <services/diskservice.h>
#include <services/partservice.h>
#include <services/bootcmd.h>
#include <services/bsod.h>
#include <stdio.h>
#include <stb.h>

#define VFS_WALK_FOLLOW_LINKS 0x01
#define VFS_WALK_FOLLOW_MOUNT 0x02

struct vfs_rec_mutex {
    kp_semaphore_t sem;
    volatile uint64_t owner;
    volatile uint32_t depth;
};

struct walk_state {
    struct vfs_dentry *head;
    struct vfs_dentry *tail;
};

static struct vfs_rec_mutex s_lock;
static struct vfs_mount *s_mount_list;
static struct vfs_fs_type *s_fs_list;
static struct vfs_mount *s_root_mount;
static bool              s_vfs_ready;
static struct vfs_dentry *s_cwd_dentry;
static struct vfs_dentry *s_cwd_list;
static struct vfs_file *s_fd_table[VFS_MAX_FDS];
static vfs_uid_t s_uid;
static vfs_gid_t s_gid;
static uint32_t s_umask = 0022;

static uint64_t vfs_current_tid(void)
{
    thread_t *t = sched_get_current();
    return t ? t->tid : 0;
}

static void rec_mutex_init(struct vfs_rec_mutex *m)
{
    m->sem.count = 1;
    m->owner = (uint64_t)-1;
    m->depth = 0;
}

static void rec_mutex_lock(struct vfs_rec_mutex *m)
{
    uint64_t tid = vfs_current_tid();
    if (m->owner == tid) {
        m->depth++;
        return;
    }
    kp_sem_wait(&m->sem, 0xFFFF);
    m->owner = tid;
    m->depth = 1;
}

static void rec_mutex_unlock(struct vfs_rec_mutex *m)
{
    if (m->depth == 0)
        return;
    m->depth--;
    if (m->depth == 0) {
        m->owner = (uint64_t)-1;
        kp_sem_signal(&m->sem);
    }
}

void vfs_lock(void)
{
    rec_mutex_lock(&s_lock);
}

void vfs_unlock(void)
{
    rec_mutex_unlock(&s_lock);
}

int64_t vfs_now_sec(void)
{
    int64_t t = time_get_realtime_epoch_sec();
    if (t <= 0)
        t = (int64_t)time_get_uptime_sec();
    return t;
}

vfs_uid_t vfs_current_uid(void)
{
    return s_uid;
}

vfs_gid_t vfs_current_gid(void)
{
    return s_gid;
}

void vfs_set_current_uid(vfs_uid_t uid)
{
    s_uid = uid;
}

void vfs_set_current_gid(vfs_gid_t gid)
{
    s_gid = gid;
}

uint32_t vfs_umask_get(void)
{
    return s_umask;
}

uint32_t vfs_umask_set(uint32_t mask)
{
    uint32_t old = s_umask;
    s_umask = mask & 0777;
    return old;
}

struct vfs_inode *vfs_alloc_inode(struct vfs_super *sb)
{
    struct vfs_inode *inode = calloc(1, sizeof(*inode));
    if (!inode)
        return NULL;
    inode->sb = sb;
    inode->refcount = 1;
    inode->nlink = 1;
    int64_t now = vfs_now_sec();
    inode->atime = now;
    inode->mtime = now;
    inode->ctime = now;
    return inode;
}

void vfs_inode_put(struct vfs_inode *inode)
{
    if (!inode)
        return;
    if (--inode->refcount > 0)
        return;
    if (inode->i_op && inode->i_op->destroy_inode)
        inode->i_op->destroy_inode(inode);
    free(inode);
}

struct vfs_dentry *vfs_alloc_dentry(struct vfs_dentry *parent, const char *name)
{
    struct vfs_dentry *d = calloc(1, sizeof(*d));
    if (!d)
        return NULL;
    d->d_parent = parent;
    d->d_mount = parent ? parent->d_mount : NULL;
    d->d_name = NULL;
    if (name) {
        size_t len = strlen(name);
        d->d_name = malloc(len + 1);
        if (!d->d_name) {
            free(d);
            return NULL;
        }
        memcpy(d->d_name, name, len + 1);
    }
    return d;
}

void vfs_dentry_put_chain(struct vfs_dentry *head)
{
    while (head) {
        struct vfs_dentry *next = head->d_next;
        if (!head->d_persistent) {
            vfs_inode_put(head->d_inode);
            free(head->d_name);
            free(head);
        }
        head = next;
    }
}

static void walk_add(struct walk_state *ws, struct vfs_dentry *d)
{
    d->d_next = NULL;
    if (!ws->head)
        ws->head = d;
    if (ws->tail)
        ws->tail->d_next = d;
    ws->tail = d;
}

static struct vfs_dentry *walk_alloc(struct walk_state *ws,
                                     struct vfs_dentry *parent,
                                     const char *name)
{
    struct vfs_dentry *d = vfs_alloc_dentry(parent, name);
    if (d)
        walk_add(ws, d);
    return d;
}

static int vfs_inode_permission(struct vfs_inode *inode, int mask)
{
    if (!inode)
        return -EACCES;
    vfs_mode_t mode = inode->mode;
    if (s_uid == 0) {
        if ((mask & MAY_EXEC) && S_ISREG(mode) && !(mode & 0111))
            return -EACCES;
        return 0;
    }
    int shift;
    if (s_uid == inode->uid)
        shift = 6;
    else if (s_gid == inode->gid)
        shift = 3;
    else
        shift = 0;
    unsigned want = 0;
    if (mask & MAY_READ)
        want |= 4;
    if (mask & MAY_WRITE)
        want |= 2;
    if (mask & MAY_EXEC)
        want |= 1;
    if (((mode >> shift) & 7 & want) != want)
        return -EACCES;
    return 0;
}

static struct vfs_mount *mount_by_mountpoint(struct vfs_dentry *d)
{
    for (struct vfs_mount *m = s_mount_list; m; m = m->mnt_next) {
        if (m->mnt_mountpoint == d)
            return m;
    }
    return NULL;
}

static struct vfs_dentry *follow_mount(struct vfs_dentry *d)
{
    struct vfs_mount *m = mount_by_mountpoint(d);
    return m ? m->mnt_root : d;
}

static int comp_is(const char *s, size_t len, const char *word)
{
    size_t wl = strlen(word);
    return len == wl && !memcmp(s, word, len);
}

static int dentry_path(struct vfs_dentry *d, char *buf, size_t size);

static struct vfs_mount *mount_by_target(const char *target)
{
    for (struct vfs_mount *m = s_mount_list; m; m = m->mnt_next) {
        if (m->target && !strcmp(m->target, target))
            return m;
    }
    return NULL;
}

static void resolve_path_append(char *abs, size_t size, const char *comp,
                                size_t clen)
{
    size_t len = strlen(abs);
    if (len + 1 + clen + 1 > size)
        return;
    abs[len] = '/';
    memcpy(abs + len + 1, comp, clen);
    abs[len + 1 + clen] = '\0';
}

static void resolve_path_pop(char *abs)
{
    size_t len = strlen(abs);
    while (len > 0 && abs[len - 1] != '/')
        len--;
    if (len > 0)
        abs[len - 1] = '\0';
}

static int vfs_resolve(struct vfs_dentry *start, const char *path, int flags,
                       struct walk_state *ws, struct vfs_dentry **out)
{
    struct vfs_dentry *cur = start;
    char *rest = malloc(strlen(path) + 1);
    if (!rest)
        return -ENOMEM;
    strcpy(rest, path);
    char *p = rest;
    int links = 0;
    int err = 0;
    /* Абсолютный путь текущей позиции: нужен для пересечения точек
     * монтирования по пути - walk создаёт свежие дентеры на каждый
     * проход, и пересечение по указателю дентера не срабатывает. */
    char curabs[VFS_PATH_MAX];
    curabs[0] = '\0';
    if (start != (s_root_mount ? s_root_mount->mnt_root : NULL)) {
        char tmp[VFS_PATH_MAX];
        if (dentry_path(start, tmp, sizeof(tmp)) == 0 &&
            strcmp(tmp, "/") != 0)
            strcpy(curabs, tmp);
    }

    for (;;) {
        while (*p == '/')
            p++;
        if (*p == '\0')
            break;
        char *comp = p;
        size_t clen = 0;
        while (p[clen] && p[clen] != '/')
            clen++;
        char *after = p + clen;
        int is_final = 1;
        for (char *q = after; *q; q++) {
            if (*q != '/') {
                is_final = 0;
                break;
            }
        }
        if (comp_is(comp, clen, ".")) {
            p = after;
            continue;
        }
        if (comp_is(comp, clen, "..")) {
            if (cur->d_parent)
                cur = cur->d_parent;
            resolve_path_pop(curabs);
            p = after;
            continue;
        }
        err = vfs_inode_permission(cur->d_inode, MAY_EXEC);
        if (err)
            break;
        if (!S_ISDIR(cur->d_inode->mode)) {
            err = -ENOTDIR;
            break;
        }
        /* Пересечение точки монтирования по пути: записи в родительской
         * ФС может не быть (pivot_root: на флешке нет /dev) - lookup не
         * нужен, сразу уходим в корень смонтированной ФС. */
        if (!is_final || (flags & VFS_WALK_FOLLOW_MOUNT)) {
            char cand[VFS_PATH_MAX];
            strncpy(cand, curabs, sizeof(cand) - 1);
            cand[sizeof(cand) - 1] = '\0';
            resolve_path_append(cand, sizeof(cand), comp, clen);
            struct vfs_mount *xm =
                strlen(cand) > strlen(curabs) ? mount_by_target(cand) : NULL;
            if (xm) {
                cur = xm->mnt_root;
                strcpy(curabs, cand);
                p = after;
                continue;
            }
        }
        if (!cur->d_inode->i_op || !cur->d_inode->i_op->lookup) {
            err = -ENOTDIR;
            break;
        }
        char saved = comp[clen];
        comp[clen] = '\0';
        struct vfs_dentry *child = walk_alloc(ws, cur, comp);
        comp[clen] = saved;
        if (!child) {
            err = -ENOMEM;
            break;
        }
        err = cur->d_inode->i_op->lookup(cur->d_inode, child);
        if (err)
            break;
        if (!child->d_inode) {
            err = -ENOENT;
            break;
        }
        bool follow_link = S_ISLNK(child->d_inode->mode) &&
            ((flags & VFS_WALK_FOLLOW_LINKS) || !is_final);
        if (follow_link) {
            if (++links > VFS_MAX_SYMLINKS) {
                err = -ELOOP;
                break;
            }
            char target[VFS_PATH_MAX];
            int n = -1;
            if (child->d_inode->i_op && child->d_inode->i_op->readlink)
                n = child->d_inode->i_op->readlink(child->d_inode, target,
                                                   sizeof(target) - 1);
            if (n < 0) {
                err = n;
                break;
            }
            target[n] = '\0';
            const char *rem = after;
            while (*rem == '/')
                rem++;
            size_t need = strlen(target) + strlen(rem) + 2;
            char *nrest = malloc(need);
            if (!nrest) {
                err = -ENOMEM;
                break;
            }
            strcpy(nrest, target);
            if (*rem) {
                size_t tl = strlen(nrest);
                nrest[tl] = '/';
                strcpy(nrest + tl + 1, rem);
            }
            free(rest);
            rest = nrest;
            p = rest;
            if (target[0] == '/' && s_root_mount) {
                cur = s_root_mount->mnt_root;
                curabs[0] = '\0';
            }
            continue;
        }
        resolve_path_append(curabs, sizeof(curabs), comp, clen);
        cur = child;
        struct vfs_mount *m = mount_by_mountpoint(cur);
        if (m && (!is_final || (flags & VFS_WALK_FOLLOW_MOUNT)))
            cur = m->mnt_root;
        p = after;
    }
    free(rest);
    if (err)
        return err;
    *out = cur;
    return 0;
}

static int vfs_walk_path(const char *path, int flags, struct walk_state *ws,
                         struct vfs_dentry **out)
{
    if (!path || !*path)
        return -EINVAL;
    struct vfs_dentry *start;
    if (path[0] == '/') {
        if (!s_root_mount)
            return -ENODEV;
        start = s_root_mount->mnt_root;
    } else {
        start = s_cwd_dentry;
        if (!start)
            return -ENODEV;
    }
    int err = vfs_resolve(start, path, flags, ws, out);
    if (err)
        return err;
    size_t len = strlen(path);
    if (len > 1 && path[len - 1] == '/' && !S_ISDIR((*out)->d_inode->mode))
        return -ENOTDIR;
    return 0;
}

static int vfs_walk_parent(const char *path, struct walk_state *ws,
                           struct vfs_dentry **parent_out, char *name_buf,
                           size_t name_size)
{
    if (!path || !*path)
        return -EINVAL;
    const char *slash = NULL;
    for (const char *p = path; *p; p++) {
        if (*p == '/')
            slash = p;
    }
    struct vfs_dentry *parent = NULL;
    const char *name = path;
    int err = 0;
    if (!slash) {
        parent = s_cwd_dentry;
        if (!parent)
            return -ENODEV;
    } else if (slash == path) {
        name = slash + 1;
        if (!s_root_mount)
            return -ENODEV;
        parent = s_root_mount->mnt_root;
    } else {
        size_t plen = (size_t)(slash - path);
        char *ppath = malloc(plen + 1);
        if (!ppath)
            return -ENOMEM;
        memcpy(ppath, path, plen);
        ppath[plen] = '\0';
        err = vfs_walk_path(ppath, VFS_WALK_FOLLOW_LINKS | VFS_WALK_FOLLOW_MOUNT,
                            ws, &parent);
        free(ppath);
        if (err)
            return err;
        name = slash + 1;
    }
    while (*name == '/')
        name++;
    size_t nlen = strlen(name);
    while (nlen > 0 && name[nlen - 1] == '/')
        nlen--;
    if (nlen == 0 || nlen >= name_size)
        return -EINVAL;
    if (comp_is(name, nlen, ".") || comp_is(name, nlen, ".."))
        return -EINVAL;
    memcpy(name_buf, name, nlen);
    name_buf[nlen] = '\0';
    if (!S_ISDIR(parent->d_inode->mode))
        return -ENOTDIR;
    *parent_out = parent;
    return 0;
}

static int dentry_path(struct vfs_dentry *d, char *buf, size_t size)
{
    const char *names[64];
    int depth = 0;
    struct vfs_dentry *cur = d;
    while (cur && cur->d_parent) {
        if (cur->d_name && cur->d_name[0]) {
            if (depth >= 64)
                return -ENAMETOOLONG;
            names[depth++] = cur->d_name;
        }
        cur = cur->d_parent;
    }
    size_t off = 0;
    if (depth == 0) {
        if (size < 2)
            return -ENAMETOOLONG;
        buf[0] = '/';
        buf[1] = '\0';
        return 0;
    }
    for (int i = depth - 1; i >= 0; i--) {
        size_t nl = strlen(names[i]);
        if (off + 1 + nl + 1 > size)
            return -ENAMETOOLONG;
        buf[off++] = '/';
        memcpy(buf + off, names[i], nl);
        off += nl;
    }
    buf[off] = '\0';
    return 0;
}

static int vfs_getattr_inode(struct vfs_inode *inode, struct vfs_stat *st)
{
    memset(st, 0, sizeof(*st));
    if (inode->i_op && inode->i_op->getattr) {
        int err = inode->i_op->getattr(inode, st);
        if (err)
            return err;
    } else {
        st->mode = inode->mode;
        st->uid = inode->uid;
        st->gid = inode->gid;
        st->size = inode->size;
        st->nlink = inode->nlink;
        st->rdev = inode->rdev;
        st->atime = inode->atime;
        st->mtime = inode->mtime;
        st->ctime = inode->ctime;
    }
    st->ino = inode->ino;
    st->dev = inode->sb ? inode->sb->dev : 0;
    return 0;
}

static int vfs_setattr_dentry(struct vfs_dentry *dentry, struct vfs_iattr *attr)
{
    struct vfs_inode *inode = dentry->d_inode;
    struct vfs_super *sb = inode->sb;
    if (sb && (sb->flags & VFS_RDONLY) && attr->valid)
        return -EROFS;
    vfs_uid_t uid = s_uid;
    bool owner = (uid == inode->uid);
    if ((attr->valid & ATTR_MODE) && uid != 0 && !owner)
        return -EPERM;
    if ((attr->valid & (ATTR_UID | ATTR_GID)) && uid != 0)
        return -EPERM;
    if (attr->valid & ATTR_SIZE) {
        if (S_ISDIR(inode->mode))
            return -EISDIR;
        if (!S_ISREG(inode->mode))
            return -EINVAL;
        int err = vfs_inode_permission(inode, MAY_WRITE);
        if (err)
            return err;
        if (uid != 0 && !owner)
            return -EPERM;
    }
    if ((attr->valid & (ATTR_ATIME | ATTR_MTIME)) && uid != 0 && !owner)
        return -EPERM;
    if (attr->valid & ATTR_MODE) {
        attr->mode &= 07777;
        if (uid != 0)
            attr->mode &= ~06000;
    }
    int err = 0;
    if (inode->i_op && inode->i_op->setattr)
        err = inode->i_op->setattr(dentry, attr);
    else if (attr->valid & ATTR_SIZE)
        err = -EOPNOTSUPP;
    if (err)
        return err;
    if (attr->valid & ATTR_MODE)
        inode->mode = (inode->mode & S_IFMT) | (attr->mode & 07777);
    if (attr->valid & ATTR_UID)
        inode->uid = attr->uid;
    if (attr->valid & ATTR_GID)
        inode->gid = attr->gid;
    if (attr->valid & ATTR_ATIME)
        inode->atime = attr->atime;
    if (attr->valid & ATTR_MTIME)
        inode->mtime = attr->mtime;
    inode->ctime = vfs_now_sec();
    return 0;
}

void vfs_fs_type_foreach(void (*cb)(const char *name, void *ctx), void *ctx)
{
    for (struct vfs_fs_type *t = s_fs_list; t; t = t->next)
        cb(t->name, ctx);
}

int vfs_register_fs(struct vfs_fs_type *type)
{
    for (struct vfs_fs_type *t = s_fs_list; t; t = t->next) {
        if (!strcmp(t->name, type->name))
            return -EEXIST;
    }
    type->next = s_fs_list;
    s_fs_list = type;
    return 0;
}

static struct vfs_fs_type *find_fs_type(const char *name)
{
    for (struct vfs_fs_type *t = s_fs_list; t; t = t->next) {
        if (!strcmp(t->name, name))
            return t;
    }
    return NULL;
}

static int finish_mount(struct vfs_mount *mnt, struct vfs_dentry *mountpoint)
{
    struct vfs_super *sb = mnt->sb;
    if (!sb || !sb->s_root)
        return -EINVAL;
    sb->fs_type = mnt->fs_type;
    struct vfs_dentry *root = vfs_alloc_dentry(mountpoint, "");
    if (!root)
        return -ENOMEM;
    root->d_persistent = true;
    root->d_mount = mnt;
    root->d_inode = sb->s_root;
    sb->s_root->refcount++;
    sb->s_root_dentry = root;
    mnt->mnt_root = root;
    mnt->mnt_mountpoint = mountpoint;
    return 0;
}

static void abort_mount(struct vfs_mount *mnt)
{
    if (mnt->sb) {
        if (mnt->sb->s_op && mnt->sb->s_op->put_super)
            mnt->sb->s_op->put_super(mnt->sb);
        free(mnt->sb);
    }
    free(mnt->source);
    free(mnt->target);
    free(mnt);
}

static int do_mount_fs(struct vfs_fs_type *type, const char *source,
                       const char *target, struct vfs_dentry *mountpoint,
                       struct walk_state *ws, uint32_t flags,
                       const char *options, struct vfs_mount **out)
{
    struct vfs_mount *mnt = calloc(1, sizeof(*mnt));
    if (!mnt)
        return -ENOMEM;
    mnt->fs_type = type;
    mnt->flags = flags;
    mnt->sb = calloc(1, sizeof(struct vfs_super));
    if (!mnt->sb) {
        free(mnt);
        return -ENOMEM;
    }
    if (flags & VFS_RDONLY)
        mnt->sb->flags |= VFS_RDONLY;
    mnt->source = strdup(source ? source : "none");
    mnt->target = strdup(target ? target : "/");
    mnt->mnt_walk_list = ws ? ws->head : NULL;
    struct vfs_dentry *saved = mnt->mnt_walk_list;
    if (ws) {
        ws->head = NULL;
        ws->tail = NULL;
    }
    mnt->mnt_walk_list = saved;
    int err = type->mount(mnt, source, options, flags);
    if (err) {
        abort_mount(mnt);
        return err;
    }
    err = finish_mount(mnt, mountpoint);
    if (err) {
        abort_mount(mnt);
        return err;
    }
    mnt->mnt_next = s_mount_list;
    s_mount_list = mnt;
    *out = mnt;
    return 0;
}

static int vfs_mount_impl(const char *source, const char *target,
                          const char *fstype, uint32_t flags,
                          const char *options, struct vfs_mount **out_mnt)
{
    if (!target || target[0] == '\0')
        return -EINVAL;
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    struct vfs_dentry *td = NULL;
    int err = vfs_walk_path(target, VFS_WALK_FOLLOW_LINKS, &ws, &td);
    if (err) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return err;
    }
    if (!S_ISDIR(td->d_inode->mode)) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return -ENOTDIR;
    }
    char tbuf[VFS_PATH_MAX];
    err = dentry_path(td, tbuf, sizeof(tbuf));
    if (err) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return err;
    }
    struct vfs_mount *mnt = NULL;
    if (fstype) {
        struct vfs_fs_type *type = find_fs_type(fstype);
        if (!type) {
            vfs_dentry_put_chain(ws.head);
            vfs_unlock();
            return -ENODEV;
        }
        struct walk_state wcopy = ws;
        err = do_mount_fs(type, source, tbuf, td, &wcopy, flags, options, &mnt);
        if (err) {
            vfs_dentry_put_chain(ws.head);
            vfs_unlock();
            return err;
        }
    } else {
        int last_err = -ENODEV;
        bool done = false;
        for (struct vfs_fs_type *type = s_fs_list; type && !done; type = type->next) {
            if (!strcmp(type->name, "devfs"))
                continue;
            struct walk_state wcopy = ws;
            err = do_mount_fs(type, source, tbuf, td, &wcopy, flags, options, &mnt);
            if (!err)
                done = true;
            else
                last_err = err;
        }
        if (!done) {
            vfs_dentry_put_chain(ws.head);
            vfs_unlock();
            return last_err;
        }
    }
    if (out_mnt)
        *out_mnt = mnt;
    vfs_unlock();
    return 0;
}

int vfs_mount(const char *source, const char *target, const char *fstype,
              uint32_t flags, const char *options)
{
    return vfs_mount_impl(source, target, fstype, flags, options, NULL);
}

int vfs_umount(const char *target)
{
    if (!target)
        return -EINVAL;
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    char name[VFS_NAME_MAX];
    struct vfs_dentry *parent = NULL;
    int err = vfs_walk_parent(target, &ws, &parent, name, sizeof(name));
    if (err) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return err;
    }
    struct vfs_dentry *child = walk_alloc(&ws, parent, name);
    if (!child) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return -ENOMEM;
    }
    err = parent->d_inode->i_op->lookup(parent->d_inode, child);
    if (err || !child->d_inode) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return err ? err : -ENOENT;
    }
    struct vfs_mount *mnt = mount_by_mountpoint(child);
    if (!mnt) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return -EINVAL;
    }
    if (mnt == s_root_mount) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return -EBUSY;
    }
    for (int i = 0; i < VFS_MAX_FDS; i++) {
        if (s_fd_table[i] && s_fd_table[i]->f_dentry &&
            s_fd_table[i]->f_dentry->d_mount == mnt) {
            vfs_dentry_put_chain(ws.head);
            vfs_unlock();
            return -EBUSY;
        }
    }
    for (struct vfs_dentry *d = s_cwd_dentry; d; d = d->d_parent) {
        if (d->d_mount == mnt) {
            vfs_dentry_put_chain(ws.head);
            vfs_unlock();
            return -EBUSY;
        }
    }
    struct vfs_mount **link = &s_mount_list;
    while (*link && *link != mnt)
        link = &(*link)->mnt_next;
    if (*link)
        *link = mnt->mnt_next;
    mnt->mnt_next = NULL;
    struct vfs_super *sb = mnt->sb;
    if (sb->s_op && sb->s_op->put_super)
        sb->s_op->put_super(sb);
    struct vfs_dentry *mroot = mnt->mnt_root;
    struct vfs_inode *root_inode = sb->s_root;
    struct vfs_dentry *walk_list = mnt->mnt_walk_list;
    free(mnt->source);
    free(mnt->target);
    free(sb);
    free(mnt);
    if (mroot) {
        free(mroot->d_name);
        free(mroot);
    }
    vfs_inode_put(root_inode);
    vfs_dentry_put_chain(ws.head);
    vfs_dentry_put_chain(walk_list);
    vfs_unlock();
    return 0;
}

void vfs_mount_list(vfs_mount_cb_t cb, void *ctx)
{
    vfs_lock();
    for (struct vfs_mount *m = s_mount_list; m; m = m->mnt_next) {
        cb(m->source ? m->source : "none", m->target ? m->target : "/",
           m->fs_type ? m->fs_type->name : "?", m->flags, ctx);
    }
    vfs_unlock();
}

static int vfs_fd_alloc(struct vfs_file *file)
{
    for (int i = 0; i < VFS_MAX_FDS; i++) {
        if (!s_fd_table[i]) {
            s_fd_table[i] = file;
            return i;
        }
    }
    return -EMFILE;
}

struct vfs_file *vfs_fd_file(int fd)
{
    if (fd < 0 || fd >= VFS_MAX_FDS)
        return NULL;
    return s_fd_table[fd];
}

static void vfs_file_free(struct vfs_file *file)
{
    if (file->f_op && file->f_op->release)
        file->f_op->release(file);
    vfs_inode_put(file->f_inode);
    vfs_dentry_put_chain(file->f_walk_list);
    free(file);
}

int vfs_open(const char *path, int flags, vfs_mode_t mode)
{
    if (!path || !*path)
        return -EINVAL;
    vfs_lock();
    int acc = flags & O_ACCMODE;
    int wflags = VFS_WALK_FOLLOW_MOUNT;
    if (!(flags & O_NOFOLLOW))
        wflags |= VFS_WALK_FOLLOW_LINKS;
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    struct vfs_dentry *d = NULL;
    int err = vfs_walk_path(path, wflags, &ws, &d);
    bool existed = (err == 0);
    if (err == -ENOENT && (flags & O_CREAT)) {
        struct walk_state ws2;
        memset(&ws2, 0, sizeof(ws2));
        char name[VFS_NAME_MAX];
        struct vfs_dentry *parent = NULL;
        err = vfs_walk_parent(path, &ws2, &parent, name, sizeof(name));
        if (!err) {
            struct vfs_inode *pinode = parent->d_inode;
            if (pinode->sb && (pinode->sb->flags & VFS_RDONLY))
                err = -EROFS;
            else if (!pinode->i_op || !pinode->i_op->create)
                err = -EROFS;
            else if ((err = vfs_inode_permission(pinode, MAY_WRITE | MAY_EXEC)) == 0) {
                struct vfs_dentry *nd = walk_alloc(&ws2, parent, name);
                if (!nd)
                    err = -ENOMEM;
                else {
                    vfs_mode_t cmode = (mode & ~s_umask & 07777) | S_IFREG;
                    err = pinode->i_op->create(nd, cmode);
                    if (!err && nd->d_inode) {
                        d = nd;
                        ws = ws2;
                        existed = false;
                    }
                }
            }
        }
        if (d) {
            err = 0;
        } else {
            vfs_dentry_put_chain(ws2.head);
            vfs_dentry_put_chain(ws.head);
            vfs_unlock();
            return err ? err : -ENOENT;
        }
    } else if (err) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return err;
    }
    struct vfs_inode *inode = d->d_inode;
    if ((flags & O_CREAT) && (flags & O_EXCL) && existed) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return -EEXIST;
    }
    if (S_ISDIR(inode->mode) && acc != O_RDONLY) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return -EISDIR;
    }
    if ((flags & O_DIRECTORY) && !S_ISDIR(inode->mode)) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return -ENOTDIR;
    }
    int need = 0;
    if (acc == O_RDONLY)
        need = MAY_READ;
    else if (acc == O_WRONLY)
        need = MAY_WRITE;
    else
        need = MAY_READ | MAY_WRITE;
    err = vfs_inode_permission(inode, need);
    if (err) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return err;
    }
    if (inode->sb && (inode->sb->flags & VFS_RDONLY) && acc != O_RDONLY) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return -EROFS;
    }
    if ((flags & O_TRUNC) && acc != O_RDONLY) {
        struct vfs_iattr attr;
        memset(&attr, 0, sizeof(attr));
        attr.valid = ATTR_SIZE;
        attr.size = 0;
        err = vfs_setattr_dentry(d, &attr);
        if (err) {
            vfs_dentry_put_chain(ws.head);
            vfs_unlock();
            return err;
        }
    }
    struct vfs_file *file = calloc(1, sizeof(*file));
    if (!file) {
        vfs_dentry_put_chain(ws.head);
        vfs_unlock();
        return -ENOMEM;
    }
    file->f_dentry = d;
    file->f_walk_list = ws.head;
    ws.head = NULL;
    file->f_inode = inode;
    inode->refcount++;
    file->f_op = inode->i_fop;
    file->f_flags = flags;
    file->refcount = 1;
    if (file->f_op && file->f_op->open) {
        err = file->f_op->open(inode, file);
        if (err) {
            vfs_file_free(file);
            vfs_unlock();
            return err;
        }
    }
    if ((flags & O_APPEND) && !(file->f_op && file->f_op->open)) {
        struct vfs_stat st;
        if (vfs_getattr_inode(inode, &st) == 0)
            file->f_pos = st.size;
    }
    int fd = vfs_fd_alloc(file);
    if (fd < 0) {
        vfs_file_free(file);
        vfs_unlock();
        return fd;
    }
    vfs_unlock();
    return fd;
}

int vfs_close(int fd)
{
    vfs_lock();
    struct vfs_file *file = vfs_fd_file(fd);
    if (!file) {
        vfs_unlock();
        return -EBADF;
    }
    s_fd_table[fd] = NULL;
    vfs_file_free(file);
    vfs_unlock();
    return 0;
}

ssize_t vfs_read(int fd, void *buf, size_t count)
{
    vfs_lock();
    struct vfs_file *file = vfs_fd_file(fd);
    if (!file) {
        vfs_unlock();
        return -EBADF;
    }
    if ((file->f_flags & O_ACCMODE) == O_WRONLY) {
        vfs_unlock();
        return -EBADF;
    }
    if (!file->f_op || !file->f_op->read) {
        vfs_unlock();
        return S_ISDIR(file->f_inode->mode) ? -EISDIR : -EINVAL;
    }
    ssize_t r = file->f_op->read(file, buf, count);
    vfs_unlock();
    return r;
}

ssize_t vfs_write(int fd, const void *buf, size_t count)
{
    vfs_lock();
    struct vfs_file *file = vfs_fd_file(fd);
    if (!file) {
        vfs_unlock();
        return -EBADF;
    }
    if ((file->f_flags & O_ACCMODE) == O_RDONLY) {
        vfs_unlock();
        return -EBADF;
    }
    if (file->f_inode->sb && (file->f_inode->sb->flags & VFS_RDONLY)) {
        vfs_unlock();
        return -EROFS;
    }
    if (!file->f_op || !file->f_op->write) {
        vfs_unlock();
        return -EINVAL;
    }
    ssize_t r = file->f_op->write(file, buf, count);
    vfs_unlock();
    return r;
}

int64_t vfs_lseek(int fd, int64_t offset, int whence)
{
    vfs_lock();
    struct vfs_file *file = vfs_fd_file(fd);
    if (!file) {
        vfs_unlock();
        return -EBADF;
    }
    uint64_t new_pos = 0;
    int err = 0;
    if (file->f_op && file->f_op->llseek)
        err = file->f_op->llseek(file, offset, whence, &new_pos);
    else {
        int64_t base = 0;
        if (whence == SEEK_SET)
            base = 0;
        else if (whence == SEEK_CUR)
            base = (int64_t)file->f_pos;
        else if (whence == SEEK_END) {
            struct vfs_stat st;
            if (vfs_getattr_inode(file->f_inode, &st) == 0)
                base = (int64_t)st.size;
        } else
            err = -EINVAL;
        if (!err) {
            int64_t np = base + offset;
            if (np < 0)
                err = -EINVAL;
            else
                new_pos = (uint64_t)np;
        }
    }
    if (err) {
        vfs_unlock();
        return err;
    }
    file->f_pos = new_pos;
    int64_t r = (int64_t)new_pos;
    vfs_unlock();
    return r;
}

int vfs_fsync(int fd)
{
    vfs_lock();
    struct vfs_file *file = vfs_fd_file(fd);
    if (!file) {
        vfs_unlock();
        return -EBADF;
    }
    int err = 0;
    if (file->f_op && file->f_op->fsync)
        err = file->f_op->fsync(file);
    if (!err && file->f_inode->sb && file->f_inode->sb->s_op &&
        file->f_inode->sb->s_op->sync_fs)
        err = file->f_inode->sb->s_op->sync_fs(file->f_inode->sb);
    vfs_unlock();
    return err;
}

int vfs_iterate(int fd, void *ctx, vfs_filldir_t filldir)
{
    vfs_lock();
    struct vfs_file *file = vfs_fd_file(fd);
    if (!file) {
        vfs_unlock();
        return -EBADF;
    }
    if (!S_ISDIR(file->f_inode->mode)) {
        vfs_unlock();
        return -ENOTDIR;
    }
    if (!file->f_op || !file->f_op->iterate) {
        vfs_unlock();
        return -EINVAL;
    }
    int err = file->f_op->iterate(file, ctx, filldir);
    vfs_unlock();
    return err;
}

int vfs_fstat(int fd, struct vfs_stat *st)
{
    vfs_lock();
    struct vfs_file *file = vfs_fd_file(fd);
    if (!file) {
        vfs_unlock();
        return -EBADF;
    }
    int err = vfs_getattr_inode(file->f_inode, st);
    vfs_unlock();
    return err;
}

static int vfs_stat_internal(const char *path, struct vfs_stat *st, bool follow)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    int wflags = VFS_WALK_FOLLOW_MOUNT;
    if (follow)
        wflags |= VFS_WALK_FOLLOW_LINKS;
    struct vfs_dentry *d = NULL;
    int err = vfs_walk_path(path, wflags, &ws, &d);
    if (!err)
        err = vfs_getattr_inode(d->d_inode, st);
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_stat(const char *path, struct vfs_stat *st)
{
    return vfs_stat_internal(path, st, true);
}

int vfs_lstat(const char *path, struct vfs_stat *st)
{
    return vfs_stat_internal(path, st, false);
}

int vfs_access(const char *path, int mask)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    struct vfs_dentry *d = NULL;
    int err = vfs_walk_path(path, VFS_WALK_FOLLOW_LINKS | VFS_WALK_FOLLOW_MOUNT,
                            &ws, &d);
    if (!err && mask)
        err = vfs_inode_permission(d->d_inode, mask);
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

static int check_parent_write(struct vfs_inode *pinode)
{
    if (pinode->sb && (pinode->sb->flags & VFS_RDONLY))
        return -EROFS;
    return vfs_inode_permission(pinode, MAY_WRITE | MAY_EXEC);
}

static int check_sticky(struct vfs_inode *parent, struct vfs_inode *inode)
{
    if (s_uid == 0)
        return 0;
    if (!(parent->mode & S_ISVTX))
        return 0;
    if (s_uid == parent->uid)
        return 0;
    if (inode && s_uid == inode->uid)
        return 0;
    return -EPERM;
}

int vfs_mkdir(const char *path, vfs_mode_t mode)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    char name[VFS_NAME_MAX];
    struct vfs_dentry *parent = NULL;
    int err = vfs_walk_parent(path, &ws, &parent, name, sizeof(name));
    if (!err) {
        struct vfs_inode *pinode = parent->d_inode;
        struct vfs_dentry *nd = NULL;
        if (!pinode->i_op || !pinode->i_op->mkdir)
            err = -EROFS;
        else if ((err = check_parent_write(pinode)) == 0) {
            nd = walk_alloc(&ws, parent, name);
            if (!nd)
                err = -ENOMEM;
            else
                err = pinode->i_op->mkdir(nd, (mode & ~s_umask & 07777) | S_IFDIR);
        }
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_rmdir(const char *path)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    char name[VFS_NAME_MAX];
    struct vfs_dentry *parent = NULL;
    int err = vfs_walk_parent(path, &ws, &parent, name, sizeof(name));
    struct vfs_dentry *d = NULL;
    if (!err) {
        d = walk_alloc(&ws, parent, name);
        if (!d)
            err = -ENOMEM;
        else
            err = parent->d_inode->i_op->lookup(parent->d_inode, d);
    }
    if (!err && (!d->d_inode || mount_by_mountpoint(d)))
        err = d->d_inode && mount_by_mountpoint(d) ? -EBUSY : -ENOENT;
    if (!err && !S_ISDIR(d->d_inode->mode))
        err = -ENOTDIR;
    if (!err)
        err = check_parent_write(parent->d_inode);
    if (!err)
        err = check_sticky(parent->d_inode, d->d_inode);
    if (!err) {
        if (!parent->d_inode->i_op->rmdir)
            err = -EROFS;
        else
            err = parent->d_inode->i_op->rmdir(d);
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_unlink(const char *path)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    char name[VFS_NAME_MAX];
    struct vfs_dentry *parent = NULL;
    int err = vfs_walk_parent(path, &ws, &parent, name, sizeof(name));
    struct vfs_dentry *d = NULL;
    if (!err) {
        d = walk_alloc(&ws, parent, name);
        if (!d)
            err = -ENOMEM;
        else
            err = parent->d_inode->i_op->lookup(parent->d_inode, d);
    }
    if (!err && !d->d_inode)
        err = -ENOENT;
    if (!err && mount_by_mountpoint(d))
        err = -EBUSY;
    if (!err && S_ISDIR(d->d_inode->mode))
        err = -EISDIR;
    if (!err)
        err = check_parent_write(parent->d_inode);
    if (!err)
        err = check_sticky(parent->d_inode, d->d_inode);
    if (!err) {
        if (!parent->d_inode->i_op->unlink)
            err = -EROFS;
        else
            err = parent->d_inode->i_op->unlink(d);
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_rename(const char *old_path, const char *new_path)
{
    vfs_lock();
    struct walk_state ws1, ws2;
    memset(&ws1, 0, sizeof(ws1));
    memset(&ws2, 0, sizeof(ws2));
    char oname[VFS_NAME_MAX], nname[VFS_NAME_MAX];
    struct vfs_dentry *oparent = NULL, *nparent = NULL;
    int err = vfs_walk_parent(old_path, &ws1, &oparent, oname, sizeof(oname));
    struct vfs_dentry *od = NULL;
    if (!err) {
        err = vfs_walk_parent(new_path, &ws2, &nparent, nname, sizeof(nname));
    }
    if (!err) {
        od = walk_alloc(&ws1, oparent, oname);
        if (!od)
            err = -ENOMEM;
        else
            err = oparent->d_inode->i_op->lookup(oparent->d_inode, od);
    }
    struct vfs_dentry *nd = NULL;
    if (!err && !od->d_inode)
        err = -ENOENT;
    if (!err && mount_by_mountpoint(od))
        err = -EBUSY;
    if (!err && oparent->d_inode->sb != nparent->d_inode->sb)
        err = -EXDEV;
    if (!err) {
        char opath[VFS_PATH_MAX], npath[VFS_PATH_MAX];
        if (dentry_path(od, opath, sizeof(opath)) == 0 &&
            dentry_path(nparent, npath, sizeof(npath)) == 0) {
            size_t ol = strlen(opath);
            if (!strncmp(npath, opath, ol) &&
                (npath[ol] == '\0' || npath[ol] == '/'))
                err = -EINVAL;
        }
    }
    if (!err)
        err = check_parent_write(oparent->d_inode);
    if (!err)
        err = check_parent_write(nparent->d_inode);
    if (!err)
        err = check_sticky(oparent->d_inode, od->d_inode);
    if (!err) {
        nd = walk_alloc(&ws2, nparent, nname);
        if (!nd)
            err = -ENOMEM;
        else {
            err = nparent->d_inode->i_op->lookup(nparent->d_inode, nd);
            if (!err && nd->d_inode && mount_by_mountpoint(nd))
                err = -EBUSY;
        }
    }
    if (!err) {
        if (!oparent->d_inode->i_op->rename)
            err = -EOPNOTSUPP;
        else
            err = oparent->d_inode->i_op->rename(od, nparent, nd);
    }
    vfs_dentry_put_chain(ws1.head);
    vfs_dentry_put_chain(ws2.head);
    vfs_unlock();
    return err;
}

int vfs_link(const char *old_path, const char *new_path)
{
    vfs_lock();
    struct walk_state ws1, ws2;
    memset(&ws1, 0, sizeof(ws1));
    memset(&ws2, 0, sizeof(ws2));
    struct vfs_dentry *od = NULL;
    int err = vfs_walk_path(old_path, VFS_WALK_FOLLOW_MOUNT, &ws1, &od);
    char nname[VFS_NAME_MAX];
    struct vfs_dentry *nparent = NULL;
    struct vfs_dentry *nd = NULL;
    if (!err)
        err = vfs_walk_parent(new_path, &ws2, &nparent, nname, sizeof(nname));
    if (!err && od->d_inode->sb != nparent->d_inode->sb)
        err = -EXDEV;
    if (!err)
        err = check_parent_write(nparent->d_inode);
    if (!err) {
        if (!nparent->d_inode->i_op->link)
            err = -EOPNOTSUPP;
        else {
            nd = walk_alloc(&ws2, nparent, nname);
            if (!nd)
                err = -ENOMEM;
            else
                err = nparent->d_inode->i_op->link(od, nd);
        }
    }
    vfs_dentry_put_chain(ws1.head);
    vfs_dentry_put_chain(ws2.head);
    vfs_unlock();
    return err;
}

int vfs_symlink(const char *target, const char *path)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    char name[VFS_NAME_MAX];
    struct vfs_dentry *parent = NULL;
    int err = vfs_walk_parent(path, &ws, &parent, name, sizeof(name));
    if (!err) {
        err = check_parent_write(parent->d_inode);
    }
    if (!err) {
        if (!parent->d_inode->i_op->symlink)
            err = -EOPNOTSUPP;
        else {
            struct vfs_dentry *nd = walk_alloc(&ws, parent, name);
            if (!nd)
                err = -ENOMEM;
            else
                err = parent->d_inode->i_op->symlink(target, nd);
        }
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

ssize_t vfs_readlink(const char *path, char *buf, size_t size)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    struct vfs_dentry *d = NULL;
    int err = vfs_walk_path(path, VFS_WALK_FOLLOW_MOUNT, &ws, &d);
    ssize_t r = err;
    if (!err) {
        if (!S_ISLNK(d->d_inode->mode))
            r = -EINVAL;
        else if (!d->d_inode->i_op || !d->d_inode->i_op->readlink)
            r = -EOPNOTSUPP;
        else
            r = d->d_inode->i_op->readlink(d->d_inode, buf, size);
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return r;
}

int vfs_mknod(const char *path, vfs_mode_t mode, vfs_dev_t rdev)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    char name[VFS_NAME_MAX];
    struct vfs_dentry *parent = NULL;
    int err = vfs_walk_parent(path, &ws, &parent, name, sizeof(name));
    if (!err)
        err = check_parent_write(parent->d_inode);
    if (!err) {
        if (!parent->d_inode->i_op->mknod)
            err = -EOPNOTSUPP;
        else {
            struct vfs_dentry *nd = walk_alloc(&ws, parent, name);
            if (!nd)
                err = -ENOMEM;
            else
                err = parent->d_inode->i_op->mknod(nd, (mode & ~s_umask) | (mode & S_IFMT), rdev);
        }
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_chdir(const char *path)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    struct vfs_dentry *d = NULL;
    int err = vfs_walk_path(path, VFS_WALK_FOLLOW_LINKS | VFS_WALK_FOLLOW_MOUNT,
                            &ws, &d);
    if (!err && !S_ISDIR(d->d_inode->mode))
        err = -ENOTDIR;
    if (!err)
        err = vfs_inode_permission(d->d_inode, MAY_EXEC);
    if (!err) {
        vfs_dentry_put_chain(s_cwd_list);
        s_cwd_list = ws.head;
        s_cwd_dentry = d;
        ws.head = NULL;
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_getcwd(char *buf, size_t size)
{
    vfs_lock();
    int err = -ENOENT;
    if (s_cwd_dentry)
        err = dentry_path(s_cwd_dentry, buf, size);
    vfs_unlock();
    return err;
}

int vfs_chmod(const char *path, vfs_mode_t mode)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    struct vfs_dentry *d = NULL;
    int err = vfs_walk_path(path, VFS_WALK_FOLLOW_LINKS | VFS_WALK_FOLLOW_MOUNT,
                            &ws, &d);
    if (!err) {
        struct vfs_iattr attr;
        memset(&attr, 0, sizeof(attr));
        attr.valid = ATTR_MODE;
        attr.mode = mode;
        err = vfs_setattr_dentry(d, &attr);
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_chown(const char *path, vfs_uid_t uid, vfs_gid_t gid)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    struct vfs_dentry *d = NULL;
    int err = vfs_walk_path(path, VFS_WALK_FOLLOW_LINKS | VFS_WALK_FOLLOW_MOUNT,
                            &ws, &d);
    if (!err) {
        struct vfs_iattr attr;
        memset(&attr, 0, sizeof(attr));
        attr.valid = ATTR_UID | ATTR_GID;
        attr.uid = uid;
        attr.gid = gid;
        err = vfs_setattr_dentry(d, &attr);
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_truncate(const char *path, uint64_t size)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    struct vfs_dentry *d = NULL;
    int err = vfs_walk_path(path, VFS_WALK_FOLLOW_LINKS | VFS_WALK_FOLLOW_MOUNT,
                            &ws, &d);
    if (!err) {
        struct vfs_iattr attr;
        memset(&attr, 0, sizeof(attr));
        attr.valid = ATTR_SIZE;
        attr.size = size;
        err = vfs_setattr_dentry(d, &attr);
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_utimes(const char *path, int64_t atime, int64_t mtime)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    struct vfs_dentry *d = NULL;
    int err = vfs_walk_path(path, VFS_WALK_FOLLOW_LINKS | VFS_WALK_FOLLOW_MOUNT,
                            &ws, &d);
    if (!err) {
        struct vfs_iattr attr;
        memset(&attr, 0, sizeof(attr));
        attr.valid = ATTR_ATIME | ATTR_MTIME;
        attr.atime = atime;
        attr.mtime = mtime;
        err = vfs_setattr_dentry(d, &attr);
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_statfs(const char *path, struct vfs_statfs *st)
{
    vfs_lock();
    struct walk_state ws;
    memset(&ws, 0, sizeof(ws));
    struct vfs_dentry *d = NULL;
    int err = vfs_walk_path(path, VFS_WALK_FOLLOW_LINKS | VFS_WALK_FOLLOW_MOUNT,
                            &ws, &d);
    if (!err) {
        struct vfs_super *sb = d->d_inode->sb;
        memset(st, 0, sizeof(*st));
        if (sb && sb->fs_type)
            strncpy(st->fstype, sb->fs_type->name, sizeof(st->fstype) - 1);
        if (sb && sb->s_op && sb->s_op->statfs)
            err = sb->s_op->statfs(sb, st);
        else
            err = -EOPNOTSUPP;
        if (sb && sb->fs_type && !st->fstype[0])
            strncpy(st->fstype, sb->fs_type->name, sizeof(st->fstype) - 1);
    }
    vfs_dentry_put_chain(ws.head);
    vfs_unlock();
    return err;
}

int vfs_sync(void)
{
    vfs_lock();
    int err = 0;
    for (struct vfs_mount *m = s_mount_list; m && !err; m = m->mnt_next) {
        if (m->sb && m->sb->s_op && m->sb->s_op->sync_fs)
            err = m->sb->s_op->sync_fs(m->sb);
    }
    vfs_unlock();
    return err;
}

struct disk_collect {
    disk_t *disks[16];
    int count;
};

static void collect_disk_cb(disk_t *d, void *ctx)
{
    struct disk_collect *c = ctx;
    if (c->count < 16)
        c->disks[c->count++] = d;
}

static void log_mount_cb(const char *source, const char *target,
                         const char *fstype, uint32_t flags, void *ctx)
{
    (void)ctx;
    (void)flags;
    kprintf(0, "[vfs] mount %s on %s type %s (%s)\n\r", source, target, fstype,
            (flags & VFS_RDONLY) ? "ro" : "rw");
}

static const char *automount_fs_hint(struct part_entry *e, int scheme,
                                     bool *skip)
{
    *skip = false;
    uint8_t g[PART_GUID_SIZE];
    if (scheme == PART_SCHEME_GPT) {
        if (!part_gpt_well_known_guid(PART_GPT_TYPE_LINUX_SWAP, g) &&
            part_guid_equal(e->type_guid, g)) {
            *skip = true;
            return NULL;
        }
        if (!part_gpt_well_known_guid(PART_GPT_TYPE_BIOS_BOOT, g) &&
            part_guid_equal(e->type_guid, g)) {
            *skip = true;
            return NULL;
        }
        if (!part_gpt_well_known_guid(PART_GPT_TYPE_EFI_SYSTEM, g) &&
            part_guid_equal(e->type_guid, g))
            return "fat";
        if (!part_gpt_well_known_guid(PART_GPT_TYPE_MS_BASIC, g) &&
            part_guid_equal(e->type_guid, g))
            return "fat";
        if (!part_gpt_well_known_guid(PART_GPT_TYPE_LINUX_FS, g) &&
            part_guid_equal(e->type_guid, g))
            return "ext4";
        return NULL;
    }
    switch (e->mbr_type) {
    case 0x82:
        *skip = true;
        return NULL;
    case 0x83:
        return "ext4";
    case 0x01:
    case 0x04:
    case 0x06:
    case 0x0B:
    case 0x0C:
    case 0x0E:
        return "fat";
    default:
        return NULL;
    }
}

/* Каталог для точки монтирования через VFS: после pivot_root /mnt может
 * опираться не на devfs-дерево. Фолбэк на devfs-узлы - для ранней
 * загрузки, пока корнем ещё является initramfs-devfs. */
static void vfs_ensure_dir(const char *path)
{
    struct vfs_stat st;
    if (vfs_stat(path, &st) == 0)
        return;
    if (vfs_mkdir(path, 0755) != 0)
        vfsdev_ensure_dir(path);
}

/* switchroot: смонтированный корневой носитель становится настоящим /,
 * виртуальные mount'ы старого корня (/dev, /dev/shm, /mnt/...) остаются
 * в списке и находятся walk'ом по целевому пути, как и после обычного
 * mount в Linux. Старый корень только отцепляется от списка: память и
 * суперблок не трогаем (devfs продолжает жить как mount на /dev).
 * Вызывать без удерживаемого vfs_lock. */
static void vfs_pivot_root(struct vfs_mount *new_root)
{
    if (!new_root || new_root == s_root_mount)
        return;
    vfs_lock();
    struct vfs_mount *old_root = s_root_mount;
    struct vfs_mount **link = &s_mount_list;
    while (*link && *link != old_root)
        link = &(*link)->mnt_next;
    if (*link)
        *link = old_root->mnt_next;
    old_root->mnt_next = NULL;
    free(old_root->target);
    old_root->target = strdup("/.old-root");
    free(new_root->target);
    new_root->target = strdup("/");
    s_root_mount = new_root;
    s_cwd_dentry = new_root->mnt_root;
    s_cwd_list = NULL;
    vfs_unlock();
    kprintf(0, "[vfs] pivot_root: %s is now on /\n\r",
            new_root->source ? new_root->source : "?");
}

static void automount_disk(disk_t *disk)
{
    struct part_table_info info;
    int err = part_read_table(disk, &info);
    if (!err && info.scheme != PART_SCHEME_NONE) {
        kprintf(0, "[vfs] %s: scheme=%s partitions=%d\n\r", disk->name,
                part_scheme_name(info.scheme), info.partition_count);
        struct part_entry parts[32];
        int n = part_list(disk, parts, 32);
        if (n < 0)
            return;
        for (int i = 0; i < n; i++) {
            struct part_entry *e = &parts[i];
            if (!e->is_logical && (e->mbr_type == 0x05 || e->mbr_type == 0x0F ||
                                   e->mbr_type == 0x85)) {
                kprintf(0, "[vfs] %s: extended container, skipping\n\r",
                        e->name);
                continue;
            }
            bool skip = false;
            const char *hint = automount_fs_hint(e, info.scheme, &skip);
            if (skip) {
                kprintf(0, "[vfs] %s: swap/boot partition, skipping\n\r",
                        e->name);
                continue;
            }
            bool is_root = bootcmd_is_root_partition(disk, e);
            char src[64], tgt[80];
            snprintf(src, sizeof(src), "/dev/%s", e->name);
            if (is_root)
                strcpy(tgt, "/");
            else {
                snprintf(tgt, sizeof(tgt), "/mnt/%s", e->name);
                vfs_ensure_dir(tgt);
            }
            int r = -ENODEV;
            struct vfs_mount *rmnt = NULL;
            if (hint)
                r = vfs_mount_impl(src, tgt, hint, 0, NULL, &rmnt);
            if (r != 0)
                r = vfs_mount_impl(src, tgt, NULL, 0, NULL, &rmnt);
            if (r != 0 && is_root) {
                snprintf(tgt, sizeof(tgt), "/mnt/%s", e->name);
                rmnt = NULL;
                vfs_ensure_dir(tgt);
                if (hint)
                    r = vfs_mount(src, tgt, hint, 0, NULL);
                if (r != 0)
                    r = vfs_mount(src, tgt, NULL, 0, NULL);
                if (r == 0)
                    kprintf(0, "[vfs] root mount on / failed, mounted %s on %s\n\r", src, tgt);
                is_root = false;
            }
            if (r == 0) {
                kprintf(0, "[vfs] automount %s on %s (%s)\n\r", src, tgt,
                        part_scheme_name(info.scheme));
                if (is_root) {
                    vfs_pivot_root(rmnt);
                    bootcmd_set_root_mounted(true);
                    kprintf(0, "[vfs] root filesystem %s mounted on /\n\r", src);
                }
            } else
                kprintf(0, "[vfs] %s: no filesystem recognized (%d)\n\r",
                        e->name, r);
        }
        return;
    }
    {
        bool is_root = bootcmd_is_root_disk(disk);
        char src[64], tgt[80];
        snprintf(src, sizeof(src), "/dev/%s", disk->name);
        if (is_root)
            strcpy(tgt, "/");
        else {
            snprintf(tgt, sizeof(tgt), "/mnt/%s", disk->name);
            vfs_ensure_dir(tgt);
        }
        struct vfs_mount *rmnt = NULL;
        int r = vfs_mount_impl(src, tgt, NULL, 0, NULL, &rmnt);
        if (r == 0) {
            kprintf(0, "[vfs] automount %s on %s (whole disk)\n\r", src,
                    tgt);
            if (is_root) {
                vfs_pivot_root(rmnt);
                bootcmd_set_root_mounted(true);
                kprintf(0, "[vfs] root filesystem %s mounted on /\n\r", src);
            }
        }
    }
}

/* ========================================================================= */
/* Hotplug: поздний automount (корень на USB-флешке, подошедшей после NVMe) */
/* и detach монтирований при извлечении диска. Извлечение корневого       */
/* носителя при смонтированной корневой ФС - критическая ошибка: BSOD.    */
/* ========================================================================= */

static bool mount_matches_disk(struct vfs_mount *mnt, const char *disk_name)
{
    const char *src = mnt->source;
    if (!src || strncmp(src, "/dev/", 5) != 0)
        return false;
    size_t len = strlen(disk_name);
    if (strncmp(src + 5, disk_name, len) != 0)
        return false;
    char c = src[5 + len];
    return c == '\0' || c == 'p' || (c >= '0' && c <= '9');
}

static bool mount_is_busy(struct vfs_mount *mnt)
{
    for (int i = 0; i < VFS_MAX_FDS; i++) {
        if (s_fd_table[i] && s_fd_table[i]->f_dentry &&
            s_fd_table[i]->f_dentry->d_mount == mnt)
            return true;
    }
    for (struct vfs_dentry *d = s_cwd_dentry; d; d = d->d_parent) {
        if (d->d_mount == mnt)
            return true;
    }
    return false;
}

/* s_lock уже удерживается */
static void detach_mount_locked(struct vfs_mount *mnt)
{
    struct vfs_mount **link = &s_mount_list;
    while (*link && *link != mnt)
        link = &(*link)->mnt_next;
    if (*link)
        *link = mnt->mnt_next;
    mnt->mnt_next = NULL;
    struct vfs_super *sb = mnt->sb;
    if (sb && sb->s_op && sb->s_op->put_super)
        sb->s_op->put_super(sb);
    struct vfs_dentry *mroot = mnt->mnt_root;
    struct vfs_inode *root_inode = sb ? sb->s_root : NULL;
    struct vfs_dentry *walk_list = mnt->mnt_walk_list;
    free(mnt->source);
    free(mnt->target);
    free(sb);
    free(mnt);
    if (mroot) {
        free(mroot->d_name);
        free(mroot);
    }
    if (root_inode)
        vfs_inode_put(root_inode);
    vfs_dentry_put_chain(walk_list);
}

/* Возвращает биты: 1 - что-то отсоединено, 2 - отсоединён корневой mount */
static int vfs_detach_disk_mounts(disk_t *disk)
{
    int flags = 0;
    vfs_lock();
    for (;;) {
        struct vfs_mount *victim = NULL;
        for (struct vfs_mount *m = s_mount_list; m; m = m->mnt_next) {
            if (m == s_root_mount)
                continue;
            if (!mount_matches_disk(m, disk->name))
                continue;
            if (mount_is_busy(m)) {
                kprintf(0, "[vfs] %s: mount %s занят, detach отложен\n\r",
                        disk->name, m->target ? m->target : "?");
                continue;
            }
            victim = m;
            break;
        }
        if (!victim)
            break;
        kprintf(0, "[vfs] %s: detach mount %s on %s\n\r", disk->name,
                victim->source ? victim->source : "?",
                victim->target ? victim->target : "?");
        if (victim->target && strcmp(victim->target, "/") == 0)
            flags |= 2;
        flags |= 1;
        detach_mount_locked(victim);
    }
    vfs_unlock();
    return flags;
}

static void vfs_disk_notify(void *ctx, disk_t *disk, bool added)
{
    (void)ctx;
    if (!s_vfs_ready || !disk)
        return;

    if (added) {
        /* Диск появился после vfs_init (USB-флешка с корнем,
           подошедшая позже NVMe): перерезолвить корень по GUID
           и смонтировать этот диск обычным automount-путём. */
        kprintf(0, "[vfs] hotplug: disk %s appeared, automount\n\r", disk->name);
        bootcmd_resolve();
        automount_disk(disk);
        return;
    }

    const struct boot_root_info *ri = bootcmd_root();
    bool is_root_disk = ri && ri->resolved && ri->disk == disk;
    bool root_mounted = ri && ri->mounted;
    int flags = vfs_detach_disk_mounts(disk);
    if (is_root_disk && (root_mounted || (flags & 2))) {
        char detail[96];
        snprintf(detail, sizeof(detail), "root device /dev/%s removed at runtime",
                 ri->part_name[0] ? ri->part_name : disk->name);
        bsod_panic("ULTRAOS: CRITICAL ERROR - ROOT FILESYSTEM LOST", detail);
    }
    if (is_root_disk)
        bootcmd_set_root_mounted(false);
}

void vfs_init(void)
{
    rec_mutex_init(&s_lock);
    s_uid = 0;
    s_gid = 0;
    s_umask = 0022;
    vfs_register_fs(&vfs_fs_devfs_type);
    vfs_register_fs(&vfs_fs_ext4_type);
    vfs_register_fs(&vfs_fs_fat_type);
    vfs_register_fs(&vfs_fs_tmpfs_type);
    vfs_register_fs(&vfs_fs_ramfs_type);
    /* /proc и /sys: общее дерево vfs_virt, содержимое строится при open */
    vfs_register_fs(&vfs_fs_proc_type);
    vfs_register_fs(&vfs_fs_sysfs_type);
    vfs_virt_init();
    if (disk_get_count() == 0)
        diskservice_init();
    vfs_lock();
    struct vfs_mount *root_mnt = NULL;
    int err = do_mount_fs(&vfs_fs_devfs_type, "devfs", "/", NULL, NULL, 0, NULL,
                          &root_mnt);
    if (err) {
        kprintf(0, "[vfs] root mount failed: %d\n\r", err);
        vfs_unlock();
        return;
    }
    s_root_mount = root_mnt;
    s_cwd_dentry = root_mnt->mnt_root;
    s_cwd_list = NULL;
    vfs_unlock();
    kprintf(0, "[vfs] devfs mounted on /\n\r");
    /* devfs и на /dev: после pivot_root на корневой диск этот mount
     * останется виртуальной ФС нового корня (switchroot из initramfs). */
    vfsdev_ensure_dir("/dev");
    if (vfs_mount("devfs", "/dev", "devfs", 0, NULL) == 0)
        kprintf(0, "[vfs] devfs mounted on /dev\n\r");
    struct disk_collect coll;
    memset(&coll, 0, sizeof(coll));
    disk_foreach(collect_disk_cb, &coll);
    for (int i = 0; i < coll.count; i++)
        automount_disk(coll.disks[i]);
    kprintf(0, "[vfs] mounts:\n\r");
    vfs_mount_list(log_mount_cb, NULL);
    if (bootcmd_root_mounted()) {
        struct vfs_stat st;
        if (vfs_stat("/dev", &st) != 0)
            vfs_mkdir("/dev", 0755);
        int r = mount_by_target("/dev")
                    ? -EEXIST
                    : vfs_mount("devfs", "/dev", "devfs", 0, NULL);
        if (r == 0)
            kprintf(0, "[vfs] devfs mounted on /dev\n\r");
        vfs_chdir("/");
    }
    /* procfs на /proc (только чтение, содержимое при open) */
    {
        struct vfs_stat st;
        if (vfs_stat("/proc", &st) != 0)
            vfs_mkdir("/proc", 0555);
        if (vfs_mount("proc", "/proc", "proc", 0, NULL) == 0)
            kprintf(0, "[vfs] procfs mounted on /proc\n\r");
        if (vfs_stat("/sys", &st) != 0)
            vfs_mkdir("/sys", 0555);
        if (vfs_mount("sysfs", "/sys", "sysfs", 0, NULL) == 0)
            kprintf(0, "[vfs] sysfs mounted on /sys\n\r");
    }
    /* настоящий tmpfs для /dev/shm (shm_open по-прежнему идёт через
       реестр memfd в syscall.c, а обычные файлы - через tmpfs) */
    {
        struct vfs_stat st;
        if (vfs_stat("/dev/shm", &st) != 0)
            vfs_mkdir("/dev/shm", 0777);
        int r = vfs_mount("tmpfs", "/dev/shm", "tmpfs", 0, "size=256M");
        if (r == 0)
            kprintf(0, "[vfs] tmpfs mounted on /dev/shm\n\r");
    }
    /* С этого момента диски могут появляться/исчезать в рантайме
       (USB hotplug, PCI rescan): VFS подхватывает их через notify. */
    s_vfs_ready = true;
    disk_set_notify_cb(vfs_disk_notify, NULL);
}
