#include "fs/tmpfs.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "board.h"
#include "core/kmem.h"
#include "core/ktime.h"
#include "core/pmem.h"

#define PAGE       PMEM_PAGE_SIZE
#define FILE_LIMIT 0x7fffffffu

struct tmpfs {
    struct mount mount;
    uint32_t next_ino;
};

struct tmpfs_node {
    struct vnode v;
    // for a directory: where it is, NULL once it has been removed
    struct tmpfs_node *parent;
    struct list entries;
    uint32_t next_seq;
    // for a file: its contents in flash, or else pages, where a missing page reads as zeros
    const uint8_t *rom;
    uint8_t **pages;
    uint32_t slots;
    // for a symbolic link
    char *target;
};

struct tmpfs_entry {
    struct list link;
    struct tmpfs_node *node;
    // entries are numbered in the order they were added, so that a directory can be read on
    // from a given point after others have been removed
    uint32_t seq;
    char name[];
};

static const struct vnode_ops tmpfs_ops;

static struct tmpfs_node *node_of(struct vnode *v)
{
    return (struct tmpfs_node *)v;
}

static struct tmpfs_node *node_new(struct tmpfs *fs, uint32_t mode, uint32_t rdev)
{
    struct tmpfs_node *n = kzalloc(sizeof *n);

    if (!n)
        return NULL;
    vnode_init(&n->v, &tmpfs_ops, &fs->mount, mode);
    n->v.ino = fs->next_ino++;
    n->v.rdev = rdev;
    list_init(&n->entries);
    return n;
}

static void pages_free(struct tmpfs_node *n, uint32_t from)
{
    for (uint32_t i = from; i < n->slots; i++) {
        pmem_free(n->pages[i]);
        n->pages[i] = NULL;
    }
    if (from == 0) {
        kfree(n->pages);
        n->pages = NULL;
        n->slots = 0;
    }
}

// A node goes when no name leads to it and nothing has it open.
static void node_maybe_free(struct tmpfs_node *n)
{
    if (n->v.nlink || n->v.refs)
        return;
    pages_free(n, 0);
    kfree(n->target);
    kfree(n);
}

static void touch(struct tmpfs_node *n)
{
    n->v.mtime = n->v.ctime = ktime_seconds();
}

static struct tmpfs_entry *find(struct tmpfs_node *dir, const char *name)
{
    struct list *at;

    for (at = dir->entries.next; at != &dir->entries; at = at->next) {
        struct tmpfs_entry *e = list_entry(at, struct tmpfs_entry, link);

        if (strcmp(e->name, name) == 0)
            return e;
    }
    return NULL;
}

static struct tmpfs_entry *entry_new(const char *name)
{
    size_t n = strlen(name) + 1;
    struct tmpfs_entry *e = kmalloc(sizeof *e + n);

    if (e)
        memcpy(e->name, name, n);
    return e;
}

static void entry_add(struct tmpfs_node *dir, struct tmpfs_entry *e, struct tmpfs_node *node)
{
    e->node = node;
    e->seq = dir->next_seq++;
    list_add_tail(&dir->entries, &e->link);
    dir->v.size += sizeof *e;
    touch(dir);
}

static void entry_remove(struct tmpfs_node *dir, struct tmpfs_entry *e)
{
    list_del(&e->link);
    kfree(e);
    dir->v.size -= sizeof *e;
    touch(dir);
}

static int tmpfs_lookup(struct vnode *dir, const char *name, struct vnode **out)
{
    struct tmpfs_node *d = node_of(dir), *found;

    if (strcmp(name, ".") == 0) {
        found = d;
    } else if (strcmp(name, "..") == 0) {
        found = d->parent;
    } else {
        struct tmpfs_entry *e = find(d, name);

        found = e ? e->node : NULL;
    }
    if (!found)
        return -ENOENT;
    *out = vnode_ref(&found->v);
    return 0;
}

// Adds a new node to dir under name; nothing is left behind if memory runs out.
static int add_node(struct tmpfs_node *dir, const char *name, uint32_t mode, uint32_t rdev, struct tmpfs_node **out)
{
    if (!dir->v.nlink)
        return -ENOENT;
    if (find(dir, name))
        return -EEXIST;

    struct tmpfs_node *n = node_new((struct tmpfs *)dir->v.mount, mode, rdev);
    struct tmpfs_entry *e = entry_new(name);

    if (!n || !e) {
        kfree(n);
        kfree(e);
        return -ENOSPC;
    }
    n->v.nlink = 1;
    entry_add(dir, e, n);
    *out = n;
    return 0;
}

static int tmpfs_create_file(struct vnode *dir, const char *name, uint32_t mode, uint32_t rdev, struct vnode **out)
{
    struct tmpfs_node *n;
    int err = add_node(node_of(dir), name, mode, rdev, &n);

    if (!err)
        *out = vnode_ref(&n->v);
    return err;
}

static int tmpfs_mkdir(struct vnode *dir, const char *name, uint32_t mode)
{
    struct tmpfs_node *d = node_of(dir), *n;
    int err = add_node(d, name, S_IFDIR | (mode & 07777), 0, &n);

    if (err)
        return err;
    // a directory's own "." and its name in the parent, and the parent gains its ".."
    n->v.nlink = 2;
    n->parent = d;
    d->v.nlink++;
    return 0;
}

static int tmpfs_symlink(struct vnode *dir, const char *name, const char *target)
{
    size_t len = strlen(target);
    char *copy = kmalloc(len + 1);
    struct tmpfs_node *n;

    if (!copy)
        return -ENOSPC;
    memcpy(copy, target, len + 1);

    int err = add_node(node_of(dir), name, S_IFLNK | 0777, 0, &n);
    if (err) {
        kfree(copy);
        return err;
    }
    n->target = copy;
    n->v.size = len;
    return 0;
}

static long tmpfs_readlink(struct vnode *v, char *buf, size_t n)
{
    struct tmpfs_node *node = node_of(v);
    size_t len = strlen(node->target);

    if (len > n)
        len = n;
    memcpy(buf, node->target, len);
    return (long)len;
}

static int tmpfs_link(struct vnode *dir, const char *name, struct vnode *target)
{
    struct tmpfs_node *d = node_of(dir), *n = node_of(target);

    if (S_ISDIR(target->mode))
        return -EPERM;
    if (!d->v.nlink)
        return -ENOENT;
    if (find(d, name))
        return -EEXIST;

    struct tmpfs_entry *e = entry_new(name);
    if (!e)
        return -ENOSPC;
    n->v.nlink++;
    n->v.ctime = ktime_seconds();
    entry_add(d, e, n);
    return 0;
}

// Takes away the name a node had in dir, and the node with it if that was its last.
static void drop(struct tmpfs_node *dir, struct tmpfs_entry *e)
{
    struct tmpfs_node *n = e->node;

    entry_remove(dir, e);
    if (S_ISDIR(n->v.mode)) {
        n->v.nlink = 0;
        n->parent = NULL;
        dir->v.nlink--;
    } else {
        n->v.nlink--;
        n->v.ctime = ktime_seconds();
    }
    node_maybe_free(n);
}

static int tmpfs_unlink(struct vnode *dir, const char *name)
{
    struct tmpfs_node *d = node_of(dir);
    struct tmpfs_entry *e = find(d, name);

    if (!e)
        return -ENOENT;
    if (S_ISDIR(e->node->v.mode))
        return -EISDIR;
    drop(d, e);
    return 0;
}

static int tmpfs_rmdir(struct vnode *dir, const char *name)
{
    struct tmpfs_node *d = node_of(dir);
    struct tmpfs_entry *e = find(d, name);

    if (!e)
        return -ENOENT;
    if (!S_ISDIR(e->node->v.mode))
        return -ENOTDIR;
    if (!list_empty(&e->node->entries))
        return -ENOTEMPTY;
    drop(d, e);
    return 0;
}

static int tmpfs_rename(struct vnode *from, const char *old, struct vnode *to, const char *new)
{
    struct tmpfs_node *f = node_of(from), *t = node_of(to);
    struct tmpfs_entry *src = find(f, old), *dst = find(t, new);

    if (!src || !t->v.nlink)
        return -ENOENT;
    struct tmpfs_node *n = src->node;
    int is_dir = S_ISDIR(n->v.mode);

    if (dst && dst->node == n)
        return 0;
    // a directory cannot be moved to somewhere inside itself
    for (struct tmpfs_node *up = t; is_dir && up; up = up->parent == up ? NULL : up->parent)
        if (up == n)
            return -EINVAL;
    if (dst) {
        int dst_dir = S_ISDIR(dst->node->v.mode);

        if (is_dir && !dst_dir)
            return -ENOTDIR;
        if (!is_dir && dst_dir)
            return -EISDIR;
        if (dst_dir && !list_empty(&dst->node->entries))
            return -ENOTEMPTY;
    }

    // the one step that can fail comes before anything has been changed
    struct tmpfs_entry *e = entry_new(new);
    if (!e)
        return -ENOSPC;
    if (dst)
        drop(t, dst);
    entry_remove(f, src);
    entry_add(t, e, n);
    if (is_dir) {
        f->v.nlink--;
        t->v.nlink++;
        n->parent = t;
    }
    n->v.ctime = ktime_seconds();
    return 0;
}

static int tmpfs_readdir(struct vnode *dir, uint64_t *pos, struct pimix_dirent *out, char *name)
{
    struct tmpfs_node *d = node_of(dir);
    struct list *at;

    if (*pos < 2) {
        const struct tmpfs_node *n = *pos == 0 || !d->parent ? d : d->parent;

        strcpy(name, *pos == 0 ? "." : "..");
        out->ino = n->v.ino;
        out->type = PIMIX_DT_DIR;
        (*pos)++;
        return 1;
    }
    for (at = d->entries.next; at != &d->entries; at = at->next) {
        const struct tmpfs_entry *e = list_entry(at, struct tmpfs_entry, link);

        if ((uint64_t)e->seq + 2 >= *pos) {
            strcpy(name, e->name);
            out->ino = e->node->v.ino;
            out->type = (uint8_t)((e->node->v.mode & S_IFMT) >> 12);
            *pos = (uint64_t)e->seq + 3;
            return 1;
        }
    }
    return 0;
}

static long tmpfs_read(struct vnode *v, void *buf, size_t n, uint64_t offset)
{
    struct tmpfs_node *node = node_of(v);
    uint8_t *out = buf;

    if (offset >= v->size)
        return 0;
    if (n > v->size - offset)
        n = (size_t)(v->size - offset);
    if (node->rom) {
        memcpy(out, node->rom + offset, n);
        return (long)n;
    }
    for (size_t done = 0; done < n;) {
        uint32_t index = (uint32_t)((offset + done) / PAGE), within = (uint32_t)((offset + done) % PAGE);
        size_t chunk = PAGE - within < n - done ? PAGE - within : n - done;

        if (index < node->slots && node->pages[index])
            memcpy(out + done, node->pages[index] + within, chunk);
        else
            memset(out + done, 0, chunk);
        done += chunk;
    }
    return (long)n;
}

// Makes sure the array of pages reaches index.
static int slots_reach(struct tmpfs_node *n, uint32_t index)
{
    if (index < n->slots)
        return 0;

    uint32_t slots = n->slots ? n->slots : 4;
    while (slots <= index)
        slots *= 2;
    uint8_t **pages = kzalloc(slots * sizeof *pages);
    if (!pages)
        return -ENOSPC;
    if (n->slots)
        memcpy(pages, n->pages, n->slots * sizeof *pages);
    kfree(n->pages);
    n->pages = pages;
    n->slots = slots;
    return 0;
}

static uint8_t *page_for_write(struct tmpfs_node *n, uint32_t index)
{
    if (slots_reach(n, index) != 0)
        return NULL;
    if (!n->pages[index]) {
        n->pages[index] = pmem_alloc_far(PAGE, BOARD_POOL_KEPT);
        if (n->pages[index])
            memset(n->pages[index], 0, PAGE);
    }
    return n->pages[index];
}

// Copies contents that were in flash to pages, so that they can be changed.
static int leave_rom(struct tmpfs_node *n)
{
    const uint8_t *rom = n->rom;
    uint64_t size = n->v.size;

    if (!rom)
        return 0;
    for (uint64_t done = 0; done < size; done += PAGE) {
        uint8_t *page = page_for_write(n, (uint32_t)(done / PAGE));

        if (!page) {
            pages_free(n, 0);
            return -ENOSPC;
        }
        memcpy(page, rom + done, size - done < PAGE ? (size_t)(size - done) : PAGE);
    }
    n->rom = NULL;
    return 0;
}

static long tmpfs_write(struct vnode *v, const void *buf, size_t n, uint64_t offset)
{
    struct tmpfs_node *node = node_of(v);
    const uint8_t *in = buf;
    size_t done = 0;

    if (offset > FILE_LIMIT || n > FILE_LIMIT - offset)
        return -EFBIG;
    if (leave_rom(node) != 0)
        return -ENOSPC;

    while (done < n) {
        uint32_t index = (uint32_t)((offset + done) / PAGE), within = (uint32_t)((offset + done) % PAGE);
        size_t chunk = PAGE - within < n - done ? PAGE - within : n - done;
        uint8_t *page = page_for_write(node, index);

        if (!page)
            break;
        memcpy(page + within, in + done, chunk);
        done += chunk;
    }
    if (offset + done > v->size)
        v->size = offset + done;
    touch(node);
    // a write that got some of the way says how far; one that got nowhere says why
    return done || !n ? (long)done : -ENOSPC;
}

static int tmpfs_truncate(struct vnode *v, uint64_t size)
{
    struct tmpfs_node *node = node_of(v);

    if (size > FILE_LIMIT)
        return -EFBIG;
    if (size == 0)
        node->rom = NULL;
    else if (leave_rom(node) != 0)
        return -ENOSPC;

    if (size < v->size) {
        uint32_t keep = (uint32_t)((size + PAGE - 1) / PAGE);

        pages_free(node, keep);
        // what lies beyond the new end in the last page would show if the file grew again
        if (size % PAGE && keep - 1 < node->slots && node->pages[keep - 1])
            memset(node->pages[keep - 1] + size % PAGE, 0, PAGE - size % PAGE);
    }
    v->size = size;
    touch(node);
    return 0;
}

static const void *tmpfs_map(struct vnode *v, size_t *size)
{
    *size = (size_t)v->size;
    return node_of(v)->rom;
}

static void tmpfs_release(struct vnode *v)
{
    node_maybe_free(node_of(v));
}

static const struct vnode_ops tmpfs_ops = {
    .lookup = tmpfs_lookup,
    .create = tmpfs_create_file,
    .mkdir = tmpfs_mkdir,
    .unlink = tmpfs_unlink,
    .rmdir = tmpfs_rmdir,
    .rename = tmpfs_rename,
    .link = tmpfs_link,
    .symlink = tmpfs_symlink,
    .readdir = tmpfs_readdir,
    .read = tmpfs_read,
    .write = tmpfs_write,
    .truncate = tmpfs_truncate,
    .readlink = tmpfs_readlink,
    .map = tmpfs_map,
    .release = tmpfs_release,
};

static void node_free(struct tmpfs_node *n)
{
    pages_free(n, 0);
    kfree(n->target);
    kfree(n);
}

// Frees every name and every node, working down to a directory with nothing in it and back
// up by way of each directory's parent, so that no stack grows with the depth of the tree.
static void tmpfs_unmount(struct mount *m)
{
    struct tmpfs *fs = (struct tmpfs *)m;
    struct tmpfs_node *root = node_of(m->root), *n = root;

    for (;;) {
        if (!list_empty(&n->entries)) {
            struct tmpfs_entry *e = list_entry(n->entries.next, struct tmpfs_entry, link);
            struct tmpfs_node *child = e->node;

            list_del(&e->link);
            kfree(e);
            if (S_ISDIR(child->v.mode))
                n = child;
            else if (--child->v.nlink == 0)
                node_free(child);
            continue;
        }
        struct tmpfs_node *up = n->parent;
        int done = n == root;

        node_free(n);
        if (done)
            break;
        n = up;
    }
    kfree(fs);
}

// All of them share what is free of the pool, which is what any one of them could still take.
static int tmpfs_statfs(struct mount *m, struct pimix_statfs *st)
{
    struct tmpfs *fs = (struct tmpfs *)m;

    st->bsize = PAGE;
    st->blocks = pmem_total_pages();
    st->bfree = pmem_free_pages();
    st->bavail = st->bfree > BOARD_POOL_KEPT ? st->bfree - BOARD_POOL_KEPT : 0;
    st->files = fs->next_ino - 1;
    return 0;
}

static const struct mount_ops tmpfs_mount_ops = { .unmount = tmpfs_unmount, .statfs = tmpfs_statfs };

static int tmpfs_mount(struct blockdev *dev, uint32_t flags, const char *options, struct mount **out)
{
    (void)dev;
    (void)flags;
    (void)options;
    *out = tmpfs_create();
    return *out ? 0 : -ENOMEM;
}

const struct fs_type tmpfs_type = { .name = "tmpfs", .mount = tmpfs_mount };

struct mount *tmpfs_create(void)
{
    struct tmpfs *fs = kzalloc(sizeof *fs);

    if (!fs)
        return NULL;
    fs->next_ino = 1;
    fs->mount.ops = &tmpfs_mount_ops;
    fs->mount.type = tmpfs_type.name;
    strcpy(fs->mount.source, "none");
    list_init(&fs->mount.link);

    struct tmpfs_node *root = node_new(fs, S_IFDIR | 0755, 0);
    if (!root) {
        kfree(fs);
        return NULL;
    }
    root->parent = root;
    root->v.nlink = 2;
    fs->mount.root = vnode_ref(&root->v);
    return &fs->mount;
}

int tmpfs_set_rom(struct vnode *v, const void *data, size_t size)
{
    struct tmpfs_node *n = node_of(v);

    if (v->ops != &tmpfs_ops || !S_ISREG(v->mode) || n->pages || v->size)
        return -EINVAL;
    n->rom = data;
    v->size = size;
    return 0;
}
