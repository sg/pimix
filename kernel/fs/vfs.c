#include "fs/vfs.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "core/kmem.h"
#include "core/ktime.h"
#include "fs/dev.h"
#include "fs/pipe.h"

#define WALK_FOLLOW 1
#define WALK_PARENT 2

static struct vnode *root_vnode;
static struct list mounts = { &mounts, &mounts };
static uint32_t next_dev = 1;

static const struct file_ops vnode_file_ops;

void vfs_init(void)
{
    list_init(&mounts);
}

struct vnode *vnode_ref(struct vnode *v)
{
    v->refs++;
    return v;
}

void vnode_put(struct vnode *v)
{
    if (v && --v->refs == 0 && v->ops->release)
        v->ops->release(v);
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

// Replaces a directory that has a file system mounted on it by the root of that file system.
static struct vnode *cross_mounts(struct vnode *v)
{
    while (v->covered_by) {
        struct vnode *root = vnode_ref(v->covered_by->root);

        vnode_put(v);
        v = root;
    }
    return v;
}

// Looks up ".." in v, which from the root of a mounted file system is the parent of the
// directory it is mounted on.
static int parent_of(struct vnode *v, struct vnode **out)
{
    struct vnode *at = vnode_ref(v);

    while (at == at->mount->root && at->mount->covers) {
        struct vnode *below = vnode_ref(at->mount->covers);

        vnode_put(at);
        at = below;
    }
    int err = at->ops->lookup(at, "..", out);

    vnode_put(at);
    return err;
}

// Where a path starts from: the root if it is absolute, else the directory open as dirfd or
// the current one. With any_file, what dirfd has open need not be a directory.
static int start_of(int dirfd, int absolute, int any_file, struct vnode **out)
{
    struct fs_context *c = fs_context();

    if (!root_vnode)
        return -ENOENT;
    if (absolute || (dirfd == PIMIX_AT_FDCWD && !c->cwd)) {
        *out = vnode_ref(root_vnode);
    } else if (dirfd == PIMIX_AT_FDCWD) {
        *out = vnode_ref(c->cwd);
    } else {
        struct file *f = fd_file(dirfd);

        if (!f || !f->vnode)
            return -EBADF;
        if (!any_file && !S_ISDIR(f->vnode->mode))
            return -ENOTDIR;
        *out = vnode_ref(f->vnode);
    }
    return 0;
}

// Resolves a path. With WALK_PARENT it stops at the directory of the last component, copies
// that component to last, and sets *slash if the path went on with a slash after it; with
// WALK_FOLLOW as well, a last component that is a symbolic link is followed first, so that
// what comes back is where the file the link leads to is, or would be.
static int walk(int dirfd, const char *path, unsigned flags, struct vnode **out, char *last, int *slash)
{
    size_t len = strnlen(path, PIMIX_PATH_MAX);
    struct vnode *cur;
    int err, must_be_dir = 0;

    if (len == 0 || !root_vnode)
        return -ENOENT;
    if (len >= PIMIX_PATH_MAX)
        return -ENAMETOOLONG;
    err = start_of(dirfd, path[0] == '/', 0, &cur);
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
        memcpy(name, start, n);
        name[n] = 0;
        must_be_dir = is_last && slash_after;

        int stop = is_last && (flags & WALK_PARENT);
        struct vnode *next = NULL;

        if (!stop || (flags & WALK_FOLLOW)) {
            if (strcmp(name, "..") == 0)
                err = parent_of(cur, &next);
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
            return 0;
        }
        if (err)
            break;
        next = cross_mounts(next);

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
            }
            kfree(target);
            continue;
        }
        vnode_put(cur);
        cur = next;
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
    return 0;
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
    if (!*path && (at_flags & PIMIX_AT_EMPTY_PATH))
        return start_of(dirfd, 0, 1, out);
    return walk(dirfd, path, (at_flags & PIMIX_AT_SYMLINK_NOFOLLOW) ? 0 : WALK_FOLLOW, out, NULL, NULL);
}

int vfs_mount(struct mount *m, const char *path)
{
    struct vnode *dir = NULL;

    if (!root_vnode) {
        if (strcmp(path, "/") != 0)
            return -ENOENT;
    } else {
        int err = vfs_lookup(path, 1, &dir);

        if (err)
            return err;
        if (!S_ISDIR(dir->mode)) {
            vnode_put(dir);
            return -ENOTDIR;
        }
        // the reference to the directory is kept for as long as it is mounted on
        dir->covered_by = m;
    }
    m->covers = dir;
    m->dev = next_dev++;
    list_add_tail(&mounts, &m->link);
    if (!root_vnode)
        root_vnode = vnode_ref(m->root);
    return 0;
}

// Files.

struct file *file_alloc(const struct file_ops *ops, struct vnode *v, uint32_t flags)
{
    struct file *f = kzalloc(sizeof *f);

    if (f) {
        f->ops = ops;
        f->vnode = v;
        f->flags = flags;
        f->refs = 1;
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
    c->cwd = NULL;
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

static long vnode_file_write(struct file *f, const void *buf, size_t n)
{
    struct vnode *v = f->vnode;

    if (!v->ops->write)
        return -EINVAL;
    if (f->flags & PIMIX_O_APPEND)
        f->offset = v->size;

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
    int err, created = 0;

    if (flags & PIMIX_O_CREAT) {
        char name[PIMIX_NAME_MAX + 1];
        struct vnode *dir;
        int slash;
        // a link is followed to where its file is or would be, unless the caller wants to be
        // sure of making the file itself
        unsigned follow = (flags & (PIMIX_O_EXCL | PIMIX_O_NOFOLLOW)) ? 0 : WALK_FOLLOW;

        err = walk(dirfd, path, WALK_PARENT | follow, &dir, name, &slash);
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
                else if (!dir->ops->create)
                    err = -EROFS;
                else
                    err = dir->ops->create(dir, name, S_IFREG | (mode & 07777 & ~c->umask), 0, &v);
                created = !err;
            } else if (!err) {
                v = cross_mounts(v);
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
        err = walk(dirfd, path, (flags & PIMIX_O_NOFOLLOW) ? 0 : WALK_FOLLOW, &v, NULL, NULL);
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
    else if ((flags & PIMIX_O_TRUNC) && S_ISREG(v->mode) && access != PIMIX_O_RDONLY && !created)
        err = v->ops->truncate ? v->ops->truncate(v, 0) : -EROFS;
    if (err) {
        vnode_put(v);
        return err;
    }

    struct file *f = file_alloc(&vnode_file_ops, v, flags & (PIMIX_O_ACCMODE | PIMIX_O_APPEND | PIMIX_O_NONBLOCK));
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
    file_put(f);
    return 0;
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

    if (!f || !writable(f))
        return -EBADF;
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

    if (!f || !writable(f))
        return -EBADF;
    if (f->ops->size) {
        uint64_t saved = f->offset;
        f->offset = offset;
        long put = f->ops->write(f, buf, n);
        f->offset = saved;
        return put;
    }
    return v && v->ops->write ? v->ops->write(v, buf, n, offset) : -ESPIPE;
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
        st->mode = S_IFIFO | 0600;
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
    int err = vfs_lookup(path, 1, &v);

    if (err)
        return err;
    if (!S_ISDIR(v->mode)) {
        vnode_put(v);
        return -ENOTDIR;
    }
    vnode_put(c->cwd);
    c->cwd = v;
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
    vnode_ref(f->vnode);
    vnode_put(c->cwd);
    c->cwd = f->vnode;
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

long vfs_getcwd(char *buf, size_t n)
{
    struct fs_context *c = fs_context();
    char name[PIMIX_NAME_MAX + 1];
    int err = 0;

    if (!root_vnode)
        return -ENOENT;
    // the path is put together from its end, a component for each step up the tree
    char *path = kmalloc(PIMIX_PATH_MAX), *at;
    if (!path)
        return -ENOMEM;
    at = path + PIMIX_PATH_MAX - 1;
    *at = 0;

    struct vnode *v = vnode_ref(c->cwd ? c->cwd : root_vnode);
    for (;;) {
        // the name of the root of a mounted file system is that of the directory under it
        while (v == v->mount->root && v->mount->covers) {
            struct vnode *below = vnode_ref(v->mount->covers);

            vnode_put(v);
            v = below;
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
    else if (!dir->ops->create)
        err = -EROFS;
    else
        err = dir->ops->create(dir, name, mode, rdev, &v);
    if (!err)
        vnode_put(v);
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
    else if (!dir->ops->mkdir)
        err = -EROFS;
    else
        err = dir->ops->mkdir(dir, name, mode & 07777 & ~fs_context()->umask);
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
        vnode_put(v);
    }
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
        vnode_put(v);
    }
    if (!err && to_dir->ops->lookup(to_dir, new, &v) == 0) {
        if (v->covered_by)
            err = -EBUSY;
        vnode_put(v);
    }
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
    else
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
    else
        err = dir->ops->symlink ? dir->ops->symlink(dir, name, target) : -EPERM;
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
    // all ones leaves that one as it is
    if (uid != UINT32_MAX)
        v->uid = uid;
    if (gid != UINT32_MAX)
        v->gid = gid;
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
    return v->ops->truncate ? v->ops->truncate(v, size) : -EROFS;
}

int vfs_truncate(const char *path, uint64_t size)
{
    struct vnode *v;
    int err = vfs_lookup(path, 1, &v);

    if (err)
        return err;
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
    // every process is the superuser for now, who may do anything but run a file that nobody
    // may run
    if ((mode & 1) && S_ISREG(v->mode) && !(v->mode & 0111))
        err = -EACCES;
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
