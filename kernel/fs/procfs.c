#include "fs/procfs.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "core/kmem.h"
#include "fs/vfs.h"

#define FILES_MAX 24

struct proc_text {
    char *buf;
    size_t size;
    size_t len;
    // set when memory ran out, after which nothing more is added
    int failed;
};

// A file, or a directory when show is NULL.
struct proc_file {
    struct vnode v;
    const char *name;
    // what it is in: the root, or one of the directories here
    struct vnode *dir;
    void (*show)(struct proc_text *t);
    // a directory's name, which comes from the path given for a file in it
    char dir_name[12];
};

static struct proc_file files[FILES_MAX];
static unsigned file_count;
static struct vnode root;
static struct mount mount = { .type = "proc", .source = "none" };

void proc_printf(struct proc_text *t, const char *fmt, ...)
{
    while (!t->failed) {
        va_list ap;
        int n;

        va_start(ap, fmt);
        n = vsnprintf(t->buf + t->len, t->size - t->len, fmt, ap);
        va_end(ap);
        if (n < 0)
            return;
        if ((size_t)n < t->size - t->len) {
            t->len += (size_t)n;
            return;
        }
        // too long for what is left: the text moves to twice the room and this piece is
        // made again
        char *bigger = kmalloc(t->size * 2);
        if (!bigger) {
            t->failed = 1;
            return;
        }
        memcpy(bigger, t->buf, t->len);
        kfree(t->buf);
        t->buf = bigger;
        t->size *= 2;
    }
}

static struct proc_file *find(struct vnode *dir, const char *name, size_t len)
{
    for (unsigned i = 0; i < file_count; i++)
        if (files[i].dir == dir && strncmp(files[i].name, name, len) == 0 && files[i].name[len] == 0)
            return &files[i];
    return NULL;
}

static int proc_lookup(struct vnode *dir, const char *name, struct vnode **out)
{
    struct proc_file *f;

    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        *out = vnode_ref(name[1] ? &root : dir);
        return 0;
    }
    f = find(dir, name, strlen(name));
    if (!f)
        return -ENOENT;
    *out = vnode_ref(&f->v);
    return 0;
}

// The position is 2 more than the index of the next entry to look at, after . and ..
static int proc_readdir(struct vnode *dir, uint64_t *pos, struct pimix_dirent *out, char *name)
{
    if (*pos < 2) {
        strcpy(name, *pos == 0 ? "." : "..");
        out->ino = *pos == 0 ? dir->ino : root.ino;
        out->type = PIMIX_DT_DIR;
        (*pos)++;
        return 1;
    }
    for (uint64_t i = *pos - 2; i < file_count; i++) {
        const struct proc_file *f = &files[i];

        if (f->dir != dir)
            continue;
        strcpy(name, f->name);
        out->ino = f->v.ino;
        out->type = f->show ? PIMIX_DT_REG : PIMIX_DT_DIR;
        *pos = i + 3;
        return 1;
    }
    *pos = file_count + 2;
    return 0;
}

// The whole text is made again for each read, and the part asked for taken from it.
static long proc_read(struct vnode *v, void *buf, size_t n, uint64_t offset)
{
    struct proc_file *f = (struct proc_file *)v;
    struct proc_text t = { .buf = NULL, .size = 256 };
    long got = 0;

    if (v == &root || !f->show)
        return -EISDIR;
    t.buf = kmalloc(t.size);
    if (!t.buf)
        return -ENOMEM;
    t.buf[0] = 0;
    f->show(&t);
    if (t.failed) {
        got = -ENOMEM;
    } else if (offset < t.len) {
        got = (long)(n < t.len - offset ? n : t.len - offset);
        memcpy(buf, t.buf + offset, (size_t)got);
    }
    kfree(t.buf);
    return got;
}

static const struct vnode_ops proc_ops = {
    .lookup = proc_lookup,
    .readdir = proc_readdir,
    .read = proc_read,
};

static struct proc_file *add(struct vnode *dir, const char *name, unsigned mode)
{
    struct proc_file *f = &files[file_count];

    if (file_count == FILES_MAX)
        return NULL;
    vnode_init(&f->v, &proc_ops, &mount, mode);
    f->v.ino = file_count + 2;
    f->v.nlink = S_ISDIR(mode) ? 2 : 1;
    f->name = name;
    f->dir = dir;
    file_count++;
    return f;
}

int proc_add(const char *path, void (*show)(struct proc_text *t))
{
    const char *slash = strchr(path, '/');
    struct vnode *dir = &root;
    struct proc_file *f;

    if (slash) {
        size_t len = (size_t)(slash - path);

        f = find(&root, path, len);
        if (f && f->show)
            return -ENOTDIR;
        if (!f) {
            if (len >= sizeof f->dir_name)
                return -ENAMETOOLONG;
            f = add(&root, NULL, S_IFDIR | 0555);
            if (!f)
                return -ENOSPC;
            memcpy(f->dir_name, path, len);
            f->dir_name[len] = 0;
            f->name = f->dir_name;
            root.nlink++;
        }
        dir = &f->v;
        path = slash + 1;
    }
    f = add(dir, path, S_IFREG | 0444);
    if (!f)
        return -ENOSPC;
    f->show = show;
    return 0;
}

static void show_mount(const struct mount *m, void *arg)
{
    // the columns of /etc/fstab, as other systems have them in this file
    proc_printf(arg, "%s %s %s %s 0 0\n", m->source, m->target ? m->target : "?", m->type ? m->type : "?",
                m->bound ? "bind" : (m->flags & PIMIX_MS_RDONLY) ? "ro" : "rw");
}

static void show_mounts(struct proc_text *t)
{
    vfs_each_mount(show_mount, t);
}

int proc_init(void)
{
    int err;

    vnode_init(&root, &proc_ops, &mount, S_IFDIR | 0555);
    root.ino = 1;
    root.nlink = 2;
    mount.root = vnode_ref(&root);
    list_init(&mount.link);
    err = vfs_mkdir("/proc", 0555);
    if (err && err != -EEXIST)
        return err;
    err = vfs_mount(&mount, "/proc");
    return err ? err : proc_add("mounts", show_mounts);
}
