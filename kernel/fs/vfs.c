#include "fs/vfs.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "block/bcache.h"
#include "block/block.h"
#include "core/cred.h"
#include "core/kmem.h"
#include "core/ktime.h"
#include "fs/dev.h"
#include "fs/pipe.h"

#define WALK_FOLLOW 1
#define WALK_PARENT 2

#define FS_TYPES_MAX 8

// the C library the kernel is built with keeps this one for programs that ask for Linux's
#ifndef ENOTBLK
#define ENOTBLK 15
#endif

static struct vnode *root_vnode;
static struct mount *root_mount;
static struct list mounts = { &mounts, &mounts };
static uint32_t next_dev = 1;
static const struct vfs_watcher *watcher;

void vfs_watch(const struct vfs_watcher *w)
{
    watcher = w;
}
// counts the mounts made and unmounted, for a loop over them that sleeps on the way
static uint32_t mounts_changed;
static const struct fs_type *fs_types[FS_TYPES_MAX];

static const struct file_ops vnode_file_ops;

void vfs_init(void)
{
    list_init(&mounts);
}

struct vnode *vnode_ref(struct vnode *v)
{
    if (v->refs++ == 0)
        v->mount->active++;
    return v;
}

void vnode_put(struct vnode *v)
{
    if (!v || --v->refs)
        return;
    v->mount->active--;
    if (v->ops->release)
        v->ops->release(v);
}

static void mount_use(struct mount *m)
{
    if (m)
        m->users++;
}

static void mount_unuse(struct mount *m)
{
    if (m)
        m->users--;
}

void vnode_init(struct vnode *v, const struct vnode_ops *ops, struct mount *m, uint32_t mode)
{
    v->ops = ops;
    v->mount = m;
    v->mode = mode;
    v->atime = v->mtime = v->ctime = ktime_seconds();
}

static int is_dot(const char *name)
{
    return name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]));
}

// A directory is known by its vnode and the mount it was reached through, which for a
// directory mounted a second time somewhere else says which of its places is meant.

// Replaces a directory that has something mounted on it by the root of what is mounted.
static struct vnode *cross_mounts(struct vnode *v, struct mount **via)
{
    while (v->covered_by) {
        struct mount *m = v->covered_by;
        struct vnode *root = vnode_ref(m->root);

        vnode_put(v);
        v = root;
        *via = m;
    }
    return v;
}

// Looks up ".." in v, which from the root of a mount is the parent of the directory it is
// mounted on.
static int parent_of(struct vnode *v, struct mount **via, struct vnode **out)
{
    struct vnode *at = vnode_ref(v);
    struct mount *m = *via;

    while (at == m->root && m->covers) {
        struct vnode *below = vnode_ref(m->covers);

        vnode_put(at);
        at = below;
        m = m->parent;
    }
    int err = at->ops->lookup(at, "..", out);

    vnode_put(at);
    if (!err)
        *via = m;
    return err;
}

// Where a path starts from: the root if it is absolute, else the directory open as dirfd or
// the current one. With any_file, what dirfd has open need not be a directory.
static int start_of(int dirfd, int absolute, int any_file, struct vnode **out, struct mount **via)
{
    struct fs_context *c = fs_context();

    if (!root_vnode)
        return -ENOENT;
    if (absolute || (dirfd == PIMIX_AT_FDCWD && !c->cwd)) {
        *out = vnode_ref(root_vnode);
        *via = root_mount;
    } else if (dirfd == PIMIX_AT_FDCWD) {
        *out = vnode_ref(c->cwd);
        *via = c->cwd_mount;
    } else {
        struct file *f = fd_file(dirfd);

        if (!f || !f->vnode)
            return -EBADF;
        if (!any_file && !S_ISDIR(f->vnode->mode))
            return -ENOTDIR;
        *out = vnode_ref(f->vnode);
        *via = f->mount ? f->mount : f->vnode->mount;
    }
    return 0;
}

// Resolves a path. With WALK_PARENT it stops at the directory of the last component, copies
// that component to last, and sets *slash if the path went on with a slash after it; with
// WALK_FOLLOW as well, a last component that is a symbolic link is followed first, so that
// what comes back is where the file the link leads to is, or would be. *via, if asked for, is
// the mount that what comes back was reached through.
static int walk_via(int dirfd, const char *path, unsigned flags, struct vnode **out, char *last, int *slash,
                    struct mount **via)
{
    size_t len = strnlen(path, PIMIX_PATH_MAX);
    struct vnode *cur;
    struct mount *m;
    int err, must_be_dir = 0;

    if (len == 0 || !root_vnode)
        return -ENOENT;
    if (len >= PIMIX_PATH_MAX)
        return -ENAMETOOLONG;
    err = start_of(dirfd, path[0] == '/', 0, &cur, &m);
    if (err)
        return err;

    // a copy that symbolic links can be spliced into as they are met
    char *buf = kmalloc(PIMIX_PATH_MAX);
    if (!buf) {
        vnode_put(cur);
        return -ENOMEM;
    }
    memcpy(buf, path, len + 1);

    char *p = buf;
    unsigned links = 0;

    for (;;) {
        while (*p == '/')
            p++;
        if (!*p)
            break;

        char *start = p;
        while (*p && *p != '/')
            p++;
        size_t n = (size_t)(p - start);
        // tail is what follows this component, slashes included
        char *tail = p, *rest = p;
        while (*rest == '/')
            rest++;
        int is_last = !*rest, slash_after = rest != tail;
        char name[PIMIX_NAME_MAX + 1];

        if (n > PIMIX_NAME_MAX) {
            err = -ENAMETOOLONG;
            break;
        }
        if (!S_ISDIR(cur->mode)) {
            err = -ENOTDIR;
            break;
        }
        err = vfs_may(cur, VFS_MAY_RUN);
        if (err)
            break;
        memcpy(name, start, n);
        name[n] = 0;
        must_be_dir = is_last && slash_after;

        int stop = is_last && (flags & WALK_PARENT);
        struct vnode *next = NULL;
        struct mount *next_via = m;

        if (!stop || (flags & WALK_FOLLOW)) {
            if (strcmp(name, "..") == 0)
                err = parent_of(cur, &next_via, &next);
            else
                err = cur->ops->lookup(cur, name, &next);
        }
        if (stop && (!next || !S_ISLNK(next->mode))) {
            vnode_put(next);
            memcpy(last, name, n + 1);
            if (slash)
                *slash = slash_after;
            kfree(buf);
            *out = cur;
            if (via)
                *via = m;
            return 0;
        }
        if (err)
            break;
        next = cross_mounts(next, &next_via);

        if (S_ISLNK(next->mode) && (!is_last || (flags & WALK_FOLLOW) || slash_after)) {
            char *target = kmalloc(PIMIX_PATH_MAX);
            size_t tail_len = strlen(tail);
            long got = !target ? -ENOMEM : !next->ops->readlink ? -EINVAL
                                         : next->ops->readlink(next, target, PIMIX_PATH_MAX - 1);

            if (got >= 0 && ++links > VFS_SYMLINK_DEPTH)
                got = -ELOOP;
            if (got >= 0 && (size_t)got + tail_len + 1 > PIMIX_PATH_MAX)
                got = -ENAMETOOLONG;
            vnode_put(next);
            if (got < 0) {
                kfree(target);
                err = (int)got;
                break;
            }
            // the rest of the path now follows the link's target
            memmove(buf + got, tail, tail_len + 1);
            memcpy(buf, target, (size_t)got);
            p = buf;
            if (target[0] == '/') {
                vnode_put(cur);
                cur = vnode_ref(root_vnode);
                m = root_mount;
            }
            kfree(target);
            continue;
        }
        vnode_put(cur);
        cur = next;
        m = next_via;
    }
    kfree(buf);

    // a path with no last component, such as "/", has no parent to stop at
    if (!err && (flags & WALK_PARENT))
        err = -EEXIST;
    if (!err && must_be_dir && !S_ISDIR(cur->mode))
        err = -ENOTDIR;
    if (err) {
        vnode_put(cur);
        return err;
    }
    *out = cur;
    if (via)
        *via = m;
    return 0;
}

static int walk(int dirfd, const char *path, unsigned flags, struct vnode **out, char *last, int *slash)
{
    return walk_via(dirfd, path, flags, out, last, slash, NULL);
}

int vfs_lookup_at(int dirfd, const char *path, int follow, struct vnode **out)
{
    return walk(dirfd, path, follow ? WALK_FOLLOW : 0, out, NULL, NULL);
}

int vfs_lookup_parent(const char *path, struct vnode **dir, char *name)
{
    return walk(PIMIX_AT_FDCWD, path, WALK_PARENT, dir, name, NULL);
}

// The file that one of the calls with a directory and flags is about.
static int target_at(int dirfd, const char *path, uint32_t at_flags, struct vnode **out)
{
    struct mount *via;

    if (!*path && (at_flags & PIMIX_AT_EMPTY_PATH))
        return start_of(dirfd, 0, 1, out, &via);
    return walk(dirfd, path, (at_flags & PIMIX_AT_SYMLINK_NOFOLLOW) ? 0 : WALK_FOLLOW, out, NULL, NULL);
}

static int read_only(const struct vnode *v)
{
    return (v->mount->flags & PIMIX_MS_RDONLY) != 0;
}

// Whether the user and group given, with the caller's other groups, may do what `want` asks
// of a file. Root may do anything but run a file that nobody may run.
static int may_as(const struct vnode *v, unsigned want, uint32_t uid, uint32_t gid)
{
    unsigned have;

    if (uid == 0)
        return (want & VFS_MAY_RUN) && S_ISREG(v->mode) && !(v->mode & 0111) ? -EACCES : 0;
    if (uid == v->uid)
        have = v->mode >> 6;
    else if (gid == v->gid || cred_in_group(cred_current(), v->gid))
        have = v->mode >> 3;
    else
        have = v->mode;
    return (want & ~have & 7) ? -EACCES : 0;
}

int vfs_may(const struct vnode *v, unsigned want)
{
    const struct cred *c = cred_current();

    return may_as(v, want, c->euid, c->egid);
}

// Whether the caller may add and remove names in a directory.
static int may_change(const struct vnode *dir)
{
    return vfs_may(dir, VFS_MAY_WRITE | VFS_MAY_RUN);
}

// In a directory with the sticky bit, such as /tmp, a name can be removed or replaced only by
// the owner of the file, the owner of the directory, or root.
static int may_remove(const struct vnode *dir, const struct vnode *v)
{
    const struct cred *c = cred_current();

    if ((dir->mode & S_ISVTX) && c->euid && c->euid != v->uid && c->euid != dir->uid)
        return -EPERM;
    return 0;
}

static int is_owner(const struct vnode *v)
{
    const struct cred *c = cred_current();

    return c->euid == 0 || c->euid == v->uid;
}

static int attr_changed(struct vnode *v);

// A file belongs to whoever made it. File systems make each one root's, which is already
// right when root is the maker.
static void own(struct vnode *v)
{
    const struct cred *c = cred_current();

    if (c->euid || c->egid) {
        v->uid = c->euid;
        v->gid = c->egid;
        attr_changed(v);
    }
}

static void own_named(struct vnode *dir, const char *name)
{
    const struct cred *c = cred_current();
    struct vnode *v;

    if ((c->euid || c->egid) && dir->ops->lookup(dir, name, &v) == 0) {
        own(v);
        vnode_put(v);
    }
}

// Puts a mount over a directory, whose reference the mount keeps for as long as it is there.
static void attach(struct mount *m, struct vnode *dir, struct mount *via)
{
    if (dir)
        dir->covered_by = m;
    m->covers = dir;
    m->parent = via;
    mount_use(via);
    if (!m->bound)
        m->dev = next_dev++;
    list_add_tail(&mounts, &m->link);
    mounts_changed++;
}

static char *copy_of(const char *text)
{
    size_t n = strlen(text) + 1;
    char *copy = kmalloc(n);

    if (copy)
        memcpy(copy, text, n);
    return copy;
}

int vfs_mount(struct mount *m, const char *path)
{
    struct vnode *dir = NULL;
    struct mount *via = NULL;

    if (!root_vnode) {
        if (strcmp(path, "/") != 0)
            return -ENOENT;
    } else {
        int err = walk_via(PIMIX_AT_FDCWD, path, WALK_FOLLOW, &dir, NULL, NULL, &via);

        if (err)
            return err;
        if (!S_ISDIR(dir->mode)) {
            vnode_put(dir);
            return -ENOTDIR;
        }
    }
    m->target = copy_of(path);
    attach(m, dir, via);
    if (!root_vnode) {
        root_vnode = vnode_ref(m->root);
        root_mount = m;
    }
    return 0;
}

int vfs_register_fs(const struct fs_type *type)
{
    for (unsigned i = 0; i < FS_TYPES_MAX; i++) {
        if (!fs_types[i]) {
            fs_types[i] = type;
            return 0;
        }
    }
    return -ENOSPC;
}

static long path_of(struct vnode *start, struct mount *m, char *buf, size_t n);

static int device_in_use(const struct blockdev *dev)
{
    if (dev->mounted || (dev->whole && dev->whole->mounted))
        return 1;
    for (unsigned i = 0; dev->parts && i < BLOCK_PARTS_MAX; i++) {
        if (dev->parts[i].mounted)
            return 1;
    }
    return 0;
}

// Whether a file system's device has lost writes that were not reported yet, which they then are.
static int mount_lost(struct mount *m)
{
    if (!m->bdev || m->lost_told == m->bdev->lost_writes)
        return 0;
    m->lost_told = m->bdev->lost_writes;
    return -EIO;
}

static int all_mounts_lost(void)
{
    int err = 0;

    for (struct list *at = mounts.next; at != &mounts; at = at->next) {
        if (mount_lost(list_entry(at, struct mount, link)))
            err = -EIO;
    }
    return err;
}

static int remount(struct mount *m, uint32_t flags)
{
    uint32_t ro = flags & PIMIX_MS_RDONLY;
    int err = 0;

    if (ro == (m->flags & PIMIX_MS_RDONLY))
        return 0;
    if (!ro && m->bdev && m->bdev->readonly)
        return -EROFS;
    m->users++;
    if (m->ops && m->ops->remount)
        err = m->ops->remount(m, flags);
    if (!err) {
        m->flags = (m->flags & ~(uint32_t)PIMIX_MS_RDONLY) | ro;
        if (m->bdev)
            err = bcache_sync(m->bdev);
    }
    m->users--;
    return err;
}

// Makes the mount for a file system of a given kind, or of whichever kind finds its own on
// the device if type is NULL.
static int mount_fs(const char *source, const char *type, uint32_t flags, const char *options, struct mount **out)
{
    const struct fs_type *t = NULL;
    struct blockdev *dev = NULL;
    struct vnode *src;
    uint32_t lost = 0;
    int err = 0;

    if (type && strcmp(type, "auto") == 0)
        type = NULL;
    for (unsigned i = 0; type && !t && i < FS_TYPES_MAX; i++) {
        if (fs_types[i] && strcmp(fs_types[i]->name, type) == 0)
            t = fs_types[i];
    }
    if (type && !t)
        return -ENODEV;
    if (!t || t->needs_device) {
        err = walk(PIMIX_AT_FDCWD, source, WALK_FOLLOW, &src, NULL, NULL);
        if (err)
            return err;
        dev = blockdev_of(src);
        vnode_put(src);
        if (!dev)
            return -ENOTBLK;
        if (!dev->sectors)
            return -ENXIO;
        if (device_in_use(dev))
            return -EBUSY;
        if (dev->readonly)
            flags |= PIMIX_MS_RDONLY;
        // claimed before the file system reads it, which is a sleep in which another mount of
        // the same device could otherwise begin
        dev->mounted = 1;
        err = blockdev_get(dev);
        if (err) {
            dev->mounted = 0;
            return err;
        }
        bcache_forget(dev);
        lost = dev->lost_writes;
    }
    if (t) {
        err = t->mount(dev, flags, options, out);
    } else {
        err = -EINVAL;
        for (unsigned i = 0; err == -EINVAL && i < FS_TYPES_MAX; i++) {
            t = fs_types[i];
            if (t && t->needs_device)
                err = t->mount(dev, flags, options, out);
        }
    }
    if (err) {
        if (dev) {
            dev->mounted = 0;
            blockdev_put(dev);
        }
        return err;
    }
    (*out)->bdev = dev;
    (*out)->lost_told = lost;
    (*out)->flags = flags & PIMIX_MS_RDONLY;
    (*out)->type = t->name;
    return 0;
}

int vfs_mount_at(const char *source, const char *target, const char *type, uint32_t flags, const char *options)
{
    struct vnode *dir, *src;
    struct mount *via, *m = NULL;
    char *path = NULL;
    int err = cred_root() ? walk_via(PIMIX_AT_FDCWD, target, WALK_FOLLOW, &dir, NULL, NULL, &via) : -EPERM;

    if (err)
        return err;
    if (!S_ISDIR(dir->mode)) {
        err = -ENOTDIR;
    } else if (flags & PIMIX_MS_REMOUNT) {
        // only a file system itself can be changed, at the place it is mounted
        err = dir != via->root || via->bound ? -EINVAL : remount(via, flags);
        vnode_put(dir);
        return err;
    } else if (flags & PIMIX_MS_BIND) {
        err = walk(PIMIX_AT_FDCWD, source, WALK_FOLLOW, &src, NULL, NULL);
        if (!err && !S_ISDIR(src->mode)) {
            vnode_put(src);
            err = -ENOTDIR;
        }
        if (!err) {
            m = kzalloc(sizeof *m);
            if (m) {
                m->root = src;
                m->bound = src->mount;
                m->type = src->mount->type;
            } else {
                vnode_put(src);
                err = -ENOMEM;
            }
        }
    } else {
        err = mount_fs(source, type, flags, options, &m);
    }
    if (!err) {
        long n;

        path = kmalloc(PIMIX_PATH_MAX);
        n = path ? path_of(dir, via, path, PIMIX_PATH_MAX) : -ENOMEM;
        if (n > 0)
            m->target = copy_of(path);
        kfree(path);
        strncpy(m->source, source ? source : "none", sizeof m->source - 1);
        attach(m, dir, via);
        return 0;
    }
    vnode_put(dir);
    return err;
}

int vfs_umount(const char *target)
{
    struct vnode *v, *covers;
    struct mount *m, *parent;
    struct blockdev *dev;
    uint32_t lost;
    char *path;
    int err = cred_root() ? walk_via(PIMIX_AT_FDCWD, target, WALK_FOLLOW, &v, NULL, NULL, &m) : -EPERM;

    if (err)
        return err;
    // only the top of what is mounted at a place can be taken off it, and the root never
    err = v != m->root || !m->covers ? -EINVAL : 0;
    vnode_put(v);
    if (err)
        return err;
    // in use: as a place something was reached through, or for its own files and directories
    if (m->users || (!m->bound && (m->active != 1 || m->root->refs != 1)))
        return -EBUSY;

    // Taken out of the tree before the file system is written out, which sleeps: from here
    // on nothing can find its way in.
    covers = m->covers;
    parent = m->parent;
    dev = m->bdev;
    path = m->target;
    lost = m->lost_told;
    covers->covered_by = NULL;
    list_del(&m->link);
    mounts_changed++;
    if (m->bound) {
        vnode_put(m->root);
        kfree(m);
    } else {
        uint32_t number = m->dev;

        if (m->ops && m->ops->unmount)
            m->ops->unmount(m);
        if (watcher && watcher->unmounted)
            watcher->unmounted(number);
    }
    if (dev) {
        err = bcache_sync(dev);
        if (dev->lost_writes != lost)
            err = -EIO;
        dev->mounted = 0;
        blockdev_put(dev);
    }
    vnode_put(covers);
    mount_unuse(parent);
    kfree(path);
    return err;
}

int vfs_statfs(const char *path, struct pimix_statfs *st)
{
    struct vnode *v;
    struct mount *m;
    int err = vfs_lookup(path, 1, &v);

    if (err)
        return err;
    m = v->mount;
    memset(st, 0, sizeof *st);
    st->bsize = 4096;
    st->namemax = PIMIX_NAME_MAX;
    if (m->ops && m->ops->statfs)
        err = m->ops->statfs(m, st);
    st->flags = m->flags;
    strncpy(st->type, m->type ? m->type : "", sizeof st->type - 1);
    vnode_put(v);
    return err;
}

// Has every file system that can be written do what it does for a sync, or for a tick.
static int each_writable(int tick)
{
    int first = 0, err;
    uint32_t changed;
    struct list *at;

    // this sleeps, and the list may be another one when it comes back, in which case the loop starts
    // again; nothing is lost by a file system being done twice
    for (int tries = 0; tries < 8; tries++) {
        changed = mounts_changed;
        for (at = mounts.next; at != &mounts && changed == mounts_changed; at = at->next) {
            struct mount *m = list_entry(at, struct mount, link);

            if (m->bound || !m->ops || (m->flags & PIMIX_MS_RDONLY) || (tick ? !m->ops->tick : !m->ops->sync))
                continue;
            m->users++;
            err = 0;
            if (tick)
                m->ops->tick(m);
            else
                err = m->ops->sync(m);
            m->users--;
            if (err && !first)
                first = err;
        }
        if (changed == mounts_changed)
            break;
    }
    return first;
}

int vfs_sync(void)
{
    int first = each_writable(0), err = bcache_sync(NULL);

    if (all_mounts_lost())
        err = -EIO;
    return first ? first : err;
}

void vfs_tick(void)
{
    each_writable(1);
}

int vfs_shutdown(void)
{
    struct list *at;
    uint32_t changed;
    int err;

    for (int tries = 0; tries < 8; tries++) {
        changed = mounts_changed;
        for (at = mounts.next; at != &mounts && changed == mounts_changed; at = at->next) {
            struct mount *m = list_entry(at, struct mount, link);

            if (!m->bound)
                remount(m, PIMIX_MS_RDONLY);
        }
        if (changed == mounts_changed)
            break;
    }
    err = bcache_sync(NULL);
    return all_mounts_lost() ? -EIO : err;
}

// The device that what is written to a file ends up on, or NULL if it stays in memory.
static struct blockdev *device_under(const struct file *f)
{
    struct vnode *v = f->vnode;

    if (!v)
        return NULL;
    if (S_ISBLK(v->mode))
        return blockdev_of(v);
    return S_ISREG(v->mode) || S_ISDIR(v->mode) ? v->mount->bdev : NULL;
}

// Whether that device has lost writes since the file was opened or this last said so. They may
// have been of another file: the cache does not know whose sectors it holds.
static int file_lost(struct file *f)
{
    struct blockdev *dev = device_under(f);

    if (!dev || f->lost_told == dev->lost_writes)
        return 0;
    f->lost_told = dev->lost_writes;
    return -EIO;
}

int vfs_fsync(int fd)
{
    struct file *f = fd_file(fd);
    struct mount *m;
    int err = 0, err2 = 0;

    if (!f)
        return -EBADF;
    if (!f->vnode)
        return -EINVAL;
    if (S_ISBLK(f->vnode->mode)) {
        struct blockdev *dev = blockdev_of(f->vnode);

        if (!dev)
            return -EINVAL;
        err = bcache_sync(dev);
        return file_lost(f) ? -EIO : err;
    }
    m = f->vnode->mount;
    m->users++;
    if (m->ops && m->ops->sync && !(m->flags & PIMIX_MS_RDONLY))
        err = m->ops->sync(m);
    if (m->bdev)
        err2 = bcache_sync(m->bdev);
    if (file_lost(f))
        err2 = -EIO;
    m->users--;
    return err ? err : err2;
}

void vfs_each_mount(void (*fn)(const struct mount *m, void *arg), void *arg)
{
    struct list *at;

    for (at = mounts.next; at != &mounts; at = at->next)
        fn(list_entry(at, struct mount, link), arg);
}

// Files.

struct file *file_alloc(const struct file_ops *ops, struct vnode *v, uint32_t flags)
{
    struct file *f = kzalloc(sizeof *f);

    if (f) {
        struct blockdev *dev;

        f->ops = ops;
        f->vnode = v;
        f->flags = flags;
        f->refs = 1;
        dev = device_under(f);
        if (dev)
            f->lost_told = dev->lost_writes;
    }
    return f;
}

struct file *file_ref(struct file *f)
{
    f->refs++;
    return f;
}

void file_put(struct file *f)
{
    if (!f || --f->refs)
        return;
    if (f->ops->close)
        f->ops->close(f);
    mount_unuse(f->mount);
    vnode_put(f->vnode);
    kfree(f);
}

struct file *fd_file(int fd)
{
    return fd >= 0 && fd < FD_MAX ? fs_context()->fd[fd] : NULL;
}

int fd_install(struct file *f, int least, int cloexec)
{
    struct fs_context *c = fs_context();

    for (int fd = least < 0 ? 0 : least; fd < FD_MAX; fd++) {
        if (!c->fd[fd]) {
            c->fd[fd] = f;
            if (cloexec)
                c->cloexec |= 1u << fd;
            else
                c->cloexec &= ~(1u << fd);
            return fd;
        }
    }
    return -EMFILE;
}

void fs_context_copy(struct fs_context *to, const struct fs_context *from)
{
    *to = *from;
    if (to->cwd)
        vnode_ref(to->cwd);
    mount_use(to->cwd_mount);
    for (int fd = 0; fd < FD_MAX; fd++)
        if (to->fd[fd])
            file_ref(to->fd[fd]);
}

void fs_context_exec(struct fs_context *c)
{
    for (int fd = 0; fd < FD_MAX; fd++) {
        if (c->fd[fd] && (c->cloexec & (1u << fd))) {
            file_put(c->fd[fd]);
            c->fd[fd] = NULL;
        }
    }
    c->cloexec = 0;
}

void fs_context_release(struct fs_context *c)
{
    for (int fd = 0; fd < FD_MAX; fd++) {
        file_put(c->fd[fd]);
        c->fd[fd] = NULL;
    }
    vnode_put(c->cwd);
    mount_unuse(c->cwd_mount);
    c->cwd = NULL;
    c->cwd_mount = NULL;
    c->cloexec = 0;
}

static int readable(const struct file *f)
{
    return (f->flags & PIMIX_O_ACCMODE) != PIMIX_O_WRONLY;
}

static int writable(const struct file *f)
{
    return (f->flags & PIMIX_O_ACCMODE) != PIMIX_O_RDONLY;
}

static long vnode_file_read(struct file *f, void *buf, size_t n)
{
    struct vnode *v = f->vnode;

    if (S_ISDIR(v->mode))
        return -EISDIR;
    if (!v->ops->read)
        return -EINVAL;

    long got = v->ops->read(v, buf, n, f->offset);
    if (got > 0)
        f->offset += (uint64_t)got;
    return got;
}

static void changing(struct vnode *v)
{
    if (watcher && watcher->changing && S_ISREG(v->mode))
        watcher->changing(v);
}

static long vnode_file_write(struct file *f, const void *buf, size_t n)
{
    struct vnode *v = f->vnode;

    if (!v->ops->write)
        return -EINVAL;
    // a file opened for writing before its file system was made read-only
    if (read_only(v))
        return -EROFS;
    if (f->flags & PIMIX_O_APPEND)
        f->offset = v->size;
    changing(v);

    long put = v->ops->write(v, buf, n, f->offset);
    if (put > 0)
        f->offset += (uint64_t)put;
    return put;
}

static const struct file_ops vnode_file_ops = {
    .read = vnode_file_read,
    .write = vnode_file_write,
};

int vfs_openat(int dirfd, const char *path, uint32_t flags, uint32_t mode)
{
    struct fs_context *c = fs_context();
    struct vnode *v = NULL;
    struct mount *via = NULL;
    int err = 0, created = 0;

    if (flags & PIMIX_O_CREAT) {
        char name[PIMIX_NAME_MAX + 1];
        struct vnode *dir;
        int slash;
        // a link is followed to where its file is or would be, unless the caller wants to be
        // sure of making the file itself
        unsigned follow = (flags & (PIMIX_O_EXCL | PIMIX_O_NOFOLLOW)) ? 0 : WALK_FOLLOW;

        err = walk_via(dirfd, path, WALK_PARENT | follow, &dir, name, &slash, &via);
        if (err == -EEXIST) {
            // a path with no last component, such as "/", is a directory that exists
            if (flags & PIMIX_O_EXCL)
                return -EEXIST;
        } else if (err) {
            return err;
        } else {
            if (is_dot(name)) {
                err = (flags & PIMIX_O_EXCL) ? -EEXIST : 0;
            } else if ((err = dir->ops->lookup(dir, name, &v)) == -ENOENT) {
                if (slash)
                    err = -EISDIR;
                else if (!dir->ops->create || read_only(dir))
                    err = -EROFS;
                else if (!(err = may_change(dir)))
                    err = dir->ops->create(dir, name, S_IFREG | (mode & 07777 & ~c->umask), 0, &v);
                created = !err;
                if (created)
                    own(v);
            } else if (!err) {
                v = cross_mounts(v, &via);
                if (flags & PIMIX_O_EXCL)
                    err = -EEXIST;
                else if (slash && !S_ISDIR(v->mode))
                    err = -ENOTDIR;
                if (err) {
                    vnode_put(v);
                    v = NULL;
                }
            }
            vnode_put(dir);
            if (err)
                return err;
        }
    }
    if (!v) {
        err = walk_via(dirfd, path, (flags & PIMIX_O_NOFOLLOW) ? 0 : WALK_FOLLOW, &v, NULL, NULL, &via);
        if (err)
            return err;
    }

    uint32_t access = flags & PIMIX_O_ACCMODE;
    if (S_ISLNK(v->mode))
        err = -ELOOP;
    else if (S_ISDIR(v->mode) && access != PIMIX_O_RDONLY)
        err = -EISDIR;
    else if (S_ISFIFO(v->mode) || S_ISSOCK(v->mode))
        err = -ENXIO;
    else if ((flags & PIMIX_O_DIRECTORY) && !S_ISDIR(v->mode))
        err = -ENOTDIR;
    else if (S_ISREG(v->mode) && access != PIMIX_O_RDONLY && read_only(v))
        err = -EROFS;
    // a file just made can be opened for anything by its maker, whatever mode it was given
    else if (!created && (err = vfs_may(v, (access != PIMIX_O_WRONLY ? VFS_MAY_READ : 0) |
                                               (access != PIMIX_O_RDONLY || (flags & PIMIX_O_TRUNC) ? VFS_MAY_WRITE : 0))))
        ;
    else if ((flags & PIMIX_O_TRUNC) && S_ISREG(v->mode) && access != PIMIX_O_RDONLY && !created) {
        changing(v);
        err = v->ops->truncate ? v->ops->truncate(v, 0) : -EROFS;
    }
    if (err) {
        vnode_put(v);
        return err;
    }

    struct file *f = file_alloc(&vnode_file_ops, v, flags & (PIMIX_O_ACCMODE | PIMIX_O_APPEND | PIMIX_O_NONBLOCK |
                                                             PIMIX_O_NOCTTY));
    if (!f) {
        vnode_put(v);
        return -ENFILE;
    }
    if (S_ISCHR(v->mode) || S_ISBLK(v->mode)) {
        err = dev_open(v, f);
        if (err) {
            // the device's close must not run for an open that it refused
            f->ops = &vnode_file_ops;
            file_put(f);
            return err;
        }
    }
    // it is about the opening only, and F_GETFL does not give it
    f->flags &= ~(uint32_t)PIMIX_O_NOCTTY;
    if (S_ISDIR(v->mode)) {
        f->mount = via;
        mount_use(via);
    }
    int fd = fd_install(f, 0, flags & PIMIX_O_CLOEXEC);
    if (fd < 0)
        file_put(f);
    return fd;
}

int vfs_close(int fd)
{
    struct fs_context *c = fs_context();
    struct file *f = fd_file(fd);

    if (!f)
        return -EBADF;
    c->fd[fd] = NULL;
    c->cloexec &= ~(1u << fd);

    struct blockdev *dev = writable(f) ? device_under(f) : NULL;
    int err = dev ? file_lost(f) : 0;
    uint32_t lost = f->lost_told;

    // a device writes what is waiting for it when it is closed, and may fail to only then
    file_put(f);
    return dev && dev->lost_writes != lost ? -EIO : err;
}

long vfs_read(int fd, void *buf, size_t n)
{
    struct file *f = fd_file(fd);

    if (!f || !readable(f))
        return -EBADF;
    return f->ops->read ? f->ops->read(f, buf, n) : -EINVAL;
}

long vfs_write(int fd, const void *buf, size_t n)
{
    struct file *f = fd_file(fd);

    int err;

    if (!f || !writable(f))
        return -EBADF;
    err = file_lost(f);
    if (err)
        return err;
    return f->ops->write ? f->ops->write(f, buf, n) : -EINVAL;
}

// Only a file that has a position can be read or written at one.
static struct vnode *positioned(struct file *f)
{
    return f && f->ops == &vnode_file_ops && S_ISREG(f->vnode->mode) ? f->vnode : NULL;
}

long vfs_pread(int fd, void *buf, size_t n, uint64_t offset)
{
    struct file *f = fd_file(fd);
    struct vnode *v = positioned(f);

    if (!f || !readable(f))
        return -EBADF;
    if (f->ops->size) {
        // a device reads at the file's own position, which is put back afterwards
        uint64_t saved = f->offset;
        f->offset = offset;
        long got = f->ops->read(f, buf, n);
        f->offset = saved;
        return got;
    }
    return v && v->ops->read ? v->ops->read(v, buf, n, offset) : -ESPIPE;
}

long vfs_pwrite(int fd, const void *buf, size_t n, uint64_t offset)
{
    struct file *f = fd_file(fd);
    struct vnode *v = positioned(f);
    int err;

    if (!f || !writable(f))
        return -EBADF;
    err = file_lost(f);
    if (err)
        return err;
    if (f->ops->size) {
        uint64_t saved = f->offset;
        f->offset = offset;
        long put = f->ops->write(f, buf, n);
        f->offset = saved;
        return put;
    }
    if (!v || !v->ops->write)
        return -ESPIPE;
    changing(v);
    return v->ops->write(v, buf, n, offset);
}

int vfs_lseek(int fd, int64_t *offset, int whence)
{
    struct file *f = fd_file(fd);
    int64_t base;

    uint64_t size;

    if (!f)
        return -EBADF;
    if (f->ops->size) {
        int err = f->ops->size(f, &size);

        if (err)
            return err;
    } else if (f->ops == &vnode_file_ops && (S_ISREG(f->vnode->mode) || S_ISDIR(f->vnode->mode))) {
        size = f->vnode->size;
    } else {
        return -ESPIPE;
    }
    switch (whence) {
    case 0: base = 0; break;
    case 1: base = (int64_t)f->offset; break;
    case 2: base = (int64_t)size; break;
    default: return -EINVAL;
    }
    if (*offset < -base || *offset > INT64_MAX - base)
        return -EINVAL;
    f->offset = (uint64_t)(base + *offset);
    *offset = (int64_t)f->offset;
    return 0;
}

static void fill_stat(const struct vnode *v, struct pimix_stat *st)
{
    memset(st, 0, sizeof *st);
    st->dev = v->mount->dev;
    st->ino = v->ino;
    st->mode = v->mode;
    st->nlink = v->nlink;
    st->uid = v->uid;
    st->gid = v->gid;
    st->rdev = v->rdev;
    st->blksize = 4096;
    st->size = v->size;
    st->blocks = (v->size + 511) / 512;
    st->atime.sec = v->atime;
    st->mtime.sec = v->mtime;
    st->ctime.sec = v->ctime;
}

int vfs_fstat(int fd, struct pimix_stat *st)
{
    struct file *f = fd_file(fd);

    if (!f)
        return -EBADF;
    if (f->vnode) {
        fill_stat(f->vnode, st);
    } else {
        memset(st, 0, sizeof *st);
        st->mode = (f->ops->kind ? f->ops->kind : S_IFIFO) | 0600;
        st->nlink = 1;
        st->blksize = 4096;
    }
    return 0;
}

int vfs_statat(int dirfd, const char *path, uint32_t at_flags, struct pimix_stat *st)
{
    struct vnode *v;
    int err = target_at(dirfd, path, at_flags, &v);

    if (err)
        return err;
    fill_stat(v, st);
    vnode_put(v);
    return 0;
}

int vfs_dup(int fd, int least, int cloexec)
{
    struct file *f = fd_file(fd);

    if (!f)
        return -EBADF;
    if (least < 0 || least >= FD_MAX)
        return -EINVAL;

    int got = fd_install(f, least, cloexec);
    if (got >= 0)
        file_ref(f);
    return got;
}

int vfs_dup2(int from, int to)
{
    struct fs_context *c = fs_context();
    struct file *f = fd_file(from);

    if (!f || to < 0 || to >= FD_MAX)
        return -EBADF;
    if (from == to)
        return to;
    file_ref(f);
    file_put(c->fd[to]);
    c->fd[to] = f;
    c->cloexec &= ~(1u << to);
    return to;
}

int vfs_pipe(int fds[2])
{
    struct file *ends[2];
    int err = pipe_create(ends);

    if (err)
        return err;
    fds[0] = fd_install(ends[0], 0, 0);
    fds[1] = fds[0] < 0 ? -1 : fd_install(ends[1], 0, 0);
    if (fds[1] < 0) {
        if (fds[0] >= 0)
            fs_context()->fd[fds[0]] = NULL;
        file_put(ends[0]);
        file_put(ends[1]);
        return -EMFILE;
    }
    return 0;
}

long vfs_fcntl(int fd, int cmd, unsigned long arg)
{
    struct fs_context *c = fs_context();
    struct file *f = fd_file(fd);

    if (!f)
        return -EBADF;
    switch (cmd) {
    case PIMIX_F_DUPFD:
        return vfs_dup(fd, (int)arg, 0);
    case PIMIX_F_DUPFD_CLOEXEC:
        return vfs_dup(fd, (int)arg, 1);
    case PIMIX_F_GETFD:
        return (c->cloexec >> fd) & 1 ? PIMIX_FD_CLOEXEC : 0;
    case PIMIX_F_SETFD:
        if (arg & PIMIX_FD_CLOEXEC)
            c->cloexec |= 1u << fd;
        else
            c->cloexec &= ~(1u << fd);
        return 0;
    case PIMIX_F_GETFL:
        return (long)f->flags;
    case PIMIX_F_SETFL:
        // the access mode was settled when the file was opened
        f->flags = (f->flags & PIMIX_O_ACCMODE) | ((uint32_t)arg & (PIMIX_O_APPEND | PIMIX_O_NONBLOCK));
        return 0;
    default:
        return -EINVAL;
    }
}

int vfs_ioctl(int fd, unsigned long request, void *arg)
{
    struct file *f = fd_file(fd);

    if (!f)
        return -EBADF;
    return f->ops->ioctl ? f->ops->ioctl(f, request, arg) : -ENOTTY;
}

long vfs_getdents(int fd, void *buf, size_t n)
{
    struct file *f = fd_file(fd);
    char name[PIMIX_NAME_MAX + 1];
    size_t used = 0;

    if (!f)
        return -EBADF;
    if (f->ops != &vnode_file_ops || !S_ISDIR(f->vnode->mode) || !f->vnode->ops->readdir)
        return -ENOTDIR;

    for (;;) {
        struct pimix_dirent entry = { 0 };
        uint64_t pos = f->offset;
        int got = f->vnode->ops->readdir(f->vnode, &pos, &entry, name);

        if (got < 0)
            return got;
        if (got == 0)
            break;

        size_t len = strlen(name) + 1;
        size_t reclen = (offsetof(struct pimix_dirent, name) + len + 3) & ~(size_t)3;
        // an entry that does not fit is left for the next call
        if (reclen > n - used)
            return used ? (long)used : -EINVAL;

        struct pimix_dirent *out = (struct pimix_dirent *)((char *)buf + used);
        out->ino = entry.ino;
        out->type = entry.type;
        out->reclen = (uint16_t)reclen;
        memcpy(out->name, name, len);
        used += reclen;
        f->offset = pos;
    }
    return (long)used;
}

int vfs_chdir(const char *path)
{
    struct fs_context *c = fs_context();
    struct vnode *v;
    struct mount *via;
    int err = walk_via(PIMIX_AT_FDCWD, path, WALK_FOLLOW, &v, NULL, NULL, &via);

    if (err)
        return err;
    err = !S_ISDIR(v->mode) ? -ENOTDIR : vfs_may(v, VFS_MAY_RUN);
    if (err) {
        vnode_put(v);
        return err;
    }
    mount_use(via);
    mount_unuse(c->cwd_mount);
    vnode_put(c->cwd);
    c->cwd = v;
    c->cwd_mount = via;
    return 0;
}

int vfs_fchdir(int fd)
{
    struct fs_context *c = fs_context();
    struct file *f = fd_file(fd);

    if (!f)
        return -EBADF;
    if (!f->vnode || !S_ISDIR(f->vnode->mode))
        return -ENOTDIR;
    if (vfs_may(f->vnode, VFS_MAY_RUN))
        return -EACCES;
    struct mount *via = f->mount ? f->mount : f->vnode->mount;

    vnode_ref(f->vnode);
    mount_use(via);
    mount_unuse(c->cwd_mount);
    vnode_put(c->cwd);
    c->cwd = f->vnode;
    c->cwd_mount = via;
    return 0;
}

// Finds the name that child has in dir.
static int name_in(struct vnode *dir, const struct vnode *child, char *name)
{
    uint64_t pos = 0;
    struct pimix_dirent entry;

    if (!dir->ops->readdir)
        return -ENOENT;
    for (;;) {
        int got = dir->ops->readdir(dir, &pos, &entry, name);

        if (got <= 0)
            return got < 0 ? got : -ENOENT;
        if (entry.ino == child->ino && !is_dot(name))
            return 0;
    }
}

// The path from the root to a directory, given with the mount it was reached through.
static long path_of(struct vnode *start, struct mount *m, char *buf, size_t n)
{
    char name[PIMIX_NAME_MAX + 1];
    int err = 0;

    // the path is put together from its end, a component for each step up the tree
    char *path = kmalloc(PIMIX_PATH_MAX), *at;
    if (!path)
        return -ENOMEM;
    at = path + PIMIX_PATH_MAX - 1;
    *at = 0;

    struct vnode *v = vnode_ref(start);
    for (;;) {
        // the name of the root of a mount is that of the directory under it
        while (v == m->root && m->covers) {
            struct vnode *below = vnode_ref(m->covers);

            vnode_put(v);
            v = below;
            m = m->parent;
        }
        if (v == root_vnode)
            break;

        struct vnode *parent;
        err = v->ops->lookup(v, "..", &parent);
        if (err)
            break;
        err = name_in(parent, v, name);
        vnode_put(v);
        v = parent;
        if (err)
            break;

        size_t len = strlen(name);
        if (len + 1 > (size_t)(at - path)) {
            err = -ENAMETOOLONG;
            break;
        }
        at -= len;
        memcpy(at, name, len);
        *--at = '/';
    }
    vnode_put(v);

    if (!err && !*at)
        *--at = '/';
    size_t len = strlen(at) + 1;
    if (!err && len > n)
        err = -ERANGE;
    if (!err)
        memcpy(buf, at, len);
    kfree(path);
    return err ? err : (long)len;
}

long vfs_getcwd(char *buf, size_t n)
{
    struct fs_context *c = fs_context();

    if (!root_vnode)
        return -ENOENT;
    return c->cwd ? path_of(c->cwd, c->cwd_mount, buf, n) : path_of(root_vnode, root_mount, buf, n);
}

int vfs_mknodat(int dirfd, const char *path, uint32_t mode, uint32_t rdev)
{
    char name[PIMIX_NAME_MAX + 1];
    struct vnode *dir, *v;
    int slash;
    int err = walk(dirfd, path, WALK_PARENT, &dir, name, &slash);

    if (err)
        return err;
    if (is_dot(name))
        err = -EEXIST;
    else if (slash)
        err = -ENOENT;
    else if (!dir->ops->create || read_only(dir))
        err = -EROFS;
    // a device file gives whoever opens it the device, so only root makes them
    else if ((S_ISCHR(mode) || S_ISBLK(mode)) && !cred_root())
        err = -EPERM;
    else if (!(err = may_change(dir)))
        err = dir->ops->create(dir, name, mode, rdev, &v);
    if (!err) {
        own(v);
        vnode_put(v);
    }
    vnode_put(dir);
    return err;
}

int vfs_mkdirat(int dirfd, const char *path, uint32_t mode)
{
    char name[PIMIX_NAME_MAX + 1];
    struct vnode *dir;
    int err = walk(dirfd, path, WALK_PARENT, &dir, name, NULL);

    if (err)
        return err;
    if (is_dot(name))
        err = -EEXIST;
    else if (!dir->ops->mkdir || read_only(dir))
        err = -EROFS;
    else if (!(err = may_change(dir)))
        err = dir->ops->mkdir(dir, name, mode & 07777 & ~fs_context()->umask);
    if (!err)
        own_named(dir, name);
    vnode_put(dir);
    return err;
}

// Removes a file, or with PIMIX_AT_REMOVEDIR a directory: the last component must not be a
// mount point, nor "." or "..".
int vfs_unlinkat(int dirfd, const char *path, uint32_t at_flags)
{
    char name[PIMIX_NAME_MAX + 1];
    struct vnode *dir, *v;
    int slash, is_dir = !!(at_flags & PIMIX_AT_REMOVEDIR);
    int err = walk(dirfd, path, WALK_PARENT, &dir, name, &slash);

    if (err)
        return err == -EEXIST ? (is_dir ? -EBUSY : -EISDIR) : err;
    if (is_dot(name)) {
        vnode_put(dir);
        return !is_dir ? -EISDIR : name[1] ? -ENOTEMPTY : -EINVAL;
    }
    err = dir->ops->lookup(dir, name, &v);
    if (!err) {
        if (v->covered_by)
            err = -EBUSY;
        else if (!is_dir && slash)
            err = -ENOTDIR;
        else
            err = may_remove(dir, v);
        vnode_put(v);
    }
    if (!err && read_only(dir))
        err = -EROFS;
    if (!err)
        err = may_change(dir);
    if (!err) {
        if (is_dir)
            err = dir->ops->rmdir ? dir->ops->rmdir(dir, name) : -EROFS;
        else
            err = dir->ops->unlink ? dir->ops->unlink(dir, name) : -EROFS;
    }
    vnode_put(dir);
    return err;
}

int vfs_renameat(int from_fd, const char *from, int to_fd, const char *to)
{
    char *old = kmalloc(2 * (PIMIX_NAME_MAX + 1)), *new = old + PIMIX_NAME_MAX + 1;
    struct vnode *from_dir = NULL, *to_dir = NULL, *v;
    int err = old ? 0 : -ENOMEM;

    if (!err)
        err = walk(from_fd, from, WALK_PARENT, &from_dir, old, NULL);
    if (!err)
        err = walk(to_fd, to, WALK_PARENT, &to_dir, new, NULL);
    if (err == -EEXIST)
        err = -EBUSY;
    if (!err && (is_dot(old) || is_dot(new)))
        err = -EINVAL;
    if (!err && from_dir->mount != to_dir->mount)
        err = -EXDEV;
    // neither the file being moved nor one it would replace may have something mounted on it
    if (!err && from_dir->ops->lookup(from_dir, old, &v) == 0) {
        if (v->covered_by)
            err = -EBUSY;
        else
            err = may_remove(from_dir, v);
        vnode_put(v);
    }
    if (!err && to_dir->ops->lookup(to_dir, new, &v) == 0) {
        if (v->covered_by)
            err = -EBUSY;
        else
            err = may_remove(to_dir, v);
        vnode_put(v);
    }
    if (!err && read_only(from_dir))
        err = -EROFS;
    if (!err && !(err = may_change(from_dir)))
        err = may_change(to_dir);
    if (!err)
        err = from_dir->ops->rename ? from_dir->ops->rename(from_dir, old, to_dir, new) : -EROFS;
    vnode_put(from_dir);
    vnode_put(to_dir);
    kfree(old);
    return err;
}

int vfs_linkat(int target_fd, const char *target, int dirfd, const char *path, uint32_t at_flags)
{
    char name[PIMIX_NAME_MAX + 1];
    struct vnode *v, *dir;
    // unlike the other calls, this one leaves a symbolic link alone unless asked to follow it
    int err = target_at(target_fd, target, (at_flags & PIMIX_AT_SYMLINK_FOLLOW) ? 0 : PIMIX_AT_SYMLINK_NOFOLLOW, &v);

    if (err)
        return err;
    err = walk(dirfd, path, WALK_PARENT, &dir, name, NULL);
    if (err) {
        vnode_put(v);
        return err;
    }
    if (is_dot(name))
        err = -EEXIST;
    else if (dir->mount != v->mount)
        err = -EXDEV;
    else if (read_only(dir))
        err = -EROFS;
    else if (!(err = may_change(dir)))
        err = dir->ops->link ? dir->ops->link(dir, name, v) : -EPERM;
    vnode_put(dir);
    vnode_put(v);
    return err;
}

int vfs_symlinkat(const char *target, int dirfd, const char *path)
{
    char name[PIMIX_NAME_MAX + 1];
    struct vnode *dir;
    int err = walk(dirfd, path, WALK_PARENT, &dir, name, NULL);

    if (err)
        return err;
    if (is_dot(name))
        err = -EEXIST;
    else if (!*target)
        err = -ENOENT;
    else if (read_only(dir))
        err = -EROFS;
    else if (!(err = may_change(dir)))
        err = dir->ops->symlink ? dir->ops->symlink(dir, name, target) : -EPERM;
    if (!err)
        own_named(dir, name);
    vnode_put(dir);
    return err;
}

long vfs_readlinkat(int dirfd, const char *path, char *buf, size_t n)
{
    struct vnode *v;
    long got = walk(dirfd, path, 0, &v, NULL, NULL);

    if (got)
        return got;
    got = S_ISLNK(v->mode) && v->ops->readlink ? v->ops->readlink(v, buf, n) : -EINVAL;
    vnode_put(v);
    return got;
}

static int attr_changed(struct vnode *v)
{
    v->ctime = ktime_seconds();
    return v->ops->attr_changed ? v->ops->attr_changed(v) : 0;
}

int vfs_chmodat(int dirfd, const char *path, uint32_t mode, uint32_t at_flags)
{
    struct vnode *v;
    int err = target_at(dirfd, path, at_flags, &v);

    if (err)
        return err;
    if (read_only(v) || !is_owner(v)) {
        err = read_only(v) ? -EROFS : -EPERM;
        vnode_put(v);
        return err;
    }
    v->mode = (v->mode & S_IFMT) | (mode & 07777);
    err = attr_changed(v);
    vnode_put(v);
    return err;
}

int vfs_chownat(int dirfd, const char *path, uint32_t uid, uint32_t gid, uint32_t at_flags)
{
    struct vnode *v;
    int err = target_at(dirfd, path, at_flags, &v);

    if (err)
        return err;
    if (read_only(v)) {
        vnode_put(v);
        return -EROFS;
    }
    // A file cannot be given away, or a user could leave files for another to answer for. Its
    // owner may only move it to a group the owner is in.
    if (!cred_root() && (!is_owner(v) || (uid != UINT32_MAX && uid != v->uid) ||
                         (gid != UINT32_MAX && gid != v->gid && gid != cred_current()->egid &&
                          !cred_in_group(cred_current(), gid)))) {
        vnode_put(v);
        return -EPERM;
    }
    // all ones leaves that one as it is
    if (uid != UINT32_MAX)
        v->uid = uid;
    if (gid != UINT32_MAX)
        v->gid = gid;
    // what the file lent of its old owner's rights does not pass to the new one
    if (!cred_root() && S_ISREG(v->mode))
        v->mode &= ~(uint32_t)(S_ISUID | S_ISGID);
    err = attr_changed(v);
    vnode_put(v);
    return err;
}

int vfs_utimensat(int dirfd, const char *path, const struct pimix_timespec times[2], uint32_t at_flags)
{
    struct vnode *v;
    int err = target_at(dirfd, path, at_flags, &v);

    if (err)
        return err;
    if (read_only(v)) {
        vnode_put(v);
        return -EROFS;
    }
    // anyone who may write a file may mark it as touched now; other times are for its owner
    int now = !times || (times[0].nsec == PIMIX_UTIME_NOW && times[1].nsec == PIMIX_UTIME_NOW);

    if (!is_owner(v) && (!now || vfs_may(v, VFS_MAY_WRITE))) {
        vnode_put(v);
        return now ? -EACCES : -EPERM;
    }
    if (!times || times[0].nsec == PIMIX_UTIME_NOW)
        v->atime = ktime_seconds();
    else if (times[0].nsec != PIMIX_UTIME_OMIT)
        v->atime = times[0].sec;
    if (!times || times[1].nsec == PIMIX_UTIME_NOW)
        v->mtime = ktime_seconds();
    else if (times[1].nsec != PIMIX_UTIME_OMIT)
        v->mtime = times[1].sec;
    err = attr_changed(v);
    vnode_put(v);
    return err;
}

static int truncate_vnode(struct vnode *v, uint64_t size)
{
    if (S_ISDIR(v->mode))
        return -EISDIR;
    if (!S_ISREG(v->mode))
        return -EINVAL;
    if (!v->ops->truncate || read_only(v))
        return -EROFS;
    changing(v);
    return v->ops->truncate(v, size);
}

int vfs_truncate(const char *path, uint64_t size)
{
    struct vnode *v;
    int err = vfs_lookup(path, 1, &v);

    if (err)
        return err;
    err = vfs_may(v, VFS_MAY_WRITE);
    if (!err)
        err = truncate_vnode(v, size);
    vnode_put(v);
    return err;
}

int vfs_ftruncate(int fd, uint64_t size)
{
    struct file *f = fd_file(fd);

    if (!f || !writable(f))
        return -EBADF;
    return f->vnode ? truncate_vnode(f->vnode, size) : -EINVAL;
}

int vfs_accessat(int dirfd, const char *path, int mode, uint32_t at_flags)
{
    struct vnode *v;
    int err = target_at(dirfd, path, at_flags & ~(uint32_t)PIMIX_AT_EACCESS, &v);

    if (err)
        return err;
    // the question is asked for the user who started the program, unless the caller says
    // otherwise: it is how a set-user-id program finds out what its user could do alone
    const struct cred *c = cred_current();

    if (at_flags & PIMIX_AT_EACCESS)
        err = may_as(v, (unsigned)mode & 7, c->euid, c->egid);
    else
        err = may_as(v, (unsigned)mode & 7, c->uid, c->gid);
    if (!err && (mode & VFS_MAY_WRITE) && read_only(v) && S_ISREG(v->mode))
        err = -EROFS;
    vnode_put(v);
    return err;
}

long vfs_read_whole(struct vnode *v, void *buf, size_t size)
{
    size_t done = 0;

    if (!v->ops->read)
        return -EINVAL;
    while (done < size) {
        long got = v->ops->read(v, (char *)buf + done, size - done, done);

        if (got < 0)
            return got;
        if (got == 0)
            break;
        done += (size_t)got;
    }
    return (long)done;
}
