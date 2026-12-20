#include "fs/bootfs.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "core/kmem.h"
#include "fs/tmpfs.h"
#include "fs/vfs.h"

static int inside(size_t size, uint32_t offset, uint32_t length)
{
    return offset <= size && length <= size - offset;
}

static int unpack_entry(const uint8_t *archive, uint32_t total, const struct bootfs_entry *e, char *path,
                        char *target)
{
    struct vnode *v;
    int err;

    if (!inside(total, e->name, 1) || !inside(total, e->data, e->size))
        return -EINVAL;
    size_t len = strnlen((const char *)archive + e->name, total - e->name);
    if (len == total - e->name || len + 2 > PIMIX_PATH_MAX)
        return -EINVAL;
    path[0] = '/';
    memcpy(path + 1, archive + e->name, len + 1);

    if (S_ISDIR(e->mode)) {
        err = vfs_mkdir(path, e->mode & 07777);
        if (err == -EEXIST)
            err = 0;
    } else if (S_ISLNK(e->mode)) {
        if (e->size >= PIMIX_PATH_MAX)
            return -EINVAL;
        memcpy(target, archive + e->data, e->size);
        target[e->size] = 0;
        return vfs_symlink(target, path);
    } else if (S_ISREG(e->mode)) {
        err = vfs_mknod(path, S_IFREG | (e->mode & 07777), 0);
    } else {
        err = -EINVAL;
    }
    // the mode in the archive is the one wanted, whatever the mask for new files is
    if (!err)
        err = vfs_chmod(path, e->mode & 07777);
    if (!err)
        err = vfs_lookup(path, 0, &v);
    if (err)
        return err;

    if (S_ISREG(e->mode))
        err = tmpfs_set_rom(v, archive + e->data, e->size);
    // the owner and time recorded in the archive, where making the file set its own
    v->uid = e->uid;
    v->gid = e->gid;
    v->mtime = v->ctime = v->atime = e->mtime;
    vnode_put(v);
    return err;
}

int bootfs_unpack(const uint8_t *archive, size_t size)
{
    uint32_t count, total;

    if (size < 16 || memcmp(archive, BOOTFS_MAGIC, 8) != 0)
        return -EINVAL;
    memcpy(&count, archive + 8, 4);
    memcpy(&total, archive + 12, 4);
    if (total > size || total < 16 || count > (total - 16) / sizeof(struct bootfs_entry))
        return -EINVAL;

    // too much for the stack of a kernel task
    char *path = kmalloc(2 * PIMIX_PATH_MAX);
    int err = path ? 0 : -ENOMEM;

    for (uint32_t i = 0; !err && i < count; i++) {
        struct bootfs_entry e;

        memcpy(&e, archive + 16 + i * sizeof e, sizeof e);
        err = unpack_entry(archive, total, &e, path, path + PIMIX_PATH_MAX);
    }
    kfree(path);
    return err;
}
