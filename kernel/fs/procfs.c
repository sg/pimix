#include "fs/procfs.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "core/kmem.h"
#include "fs/vfs.h"

#define FILES_MAX 16

struct proc_text {
    char *buf;
    size_t size;
    size_t len;
    // set when memory ran out, after which nothing more is added
    int failed;
};

struct proc_file {
    struct vnode v;
    const char *name;
    void (*show)(struct proc_text *t);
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

static int proc_lookup(struct vnode *dir, const char *name, struct vnode **out)
{
    (void)dir;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        *out = vnode_ref(&root);
        return 0;
    }
    for (unsigned i = 0; i < file_count; i++) {
        if (strcmp(files[i].name, name) == 0) {
            *out = vnode_ref(&files[i].v);
            return 0;
        }
    }
    return -ENOENT;
}

static int proc_readdir(struct vnode *dir, uint64_t *pos, struct pimix_dirent *out, char *name)
{
    (void)dir;
    if (*pos < 2) {
        strcpy(name, *pos == 0 ? "." : "..");
        out->ino = root.ino;
        out->type = PIMIX_DT_DIR;
    } else if (*pos - 2 < file_count) {
        const struct proc_file *f = &files[*pos - 2];

        strcpy(name, f->name);
        out->ino = f->v.ino;
        out->type = PIMIX_DT_REG;
    } else {
        return 0;
    }
    (*pos)++;
    return 1;
}

// The whole text is made again for each read, and the part asked for taken from it.
static long proc_read(struct vnode *v, void *buf, size_t n, uint64_t offset)
{
    struct proc_file *f = (struct proc_file *)v;
    struct proc_text t = { .buf = kmalloc(256), .size = 256 };
    long got = 0;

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

int proc_add(const char *name, void (*show)(struct proc_text *t))
{
    struct proc_file *f = &files[file_count];

    if (file_count == FILES_MAX)
        return -ENOSPC;
    vnode_init(&f->v, &proc_ops, &mount, S_IFREG | 0444);
    f->v.ino = file_count + 2;
    f->v.nlink = 1;
    f->name = name;
    f->show = show;
    file_count++;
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
