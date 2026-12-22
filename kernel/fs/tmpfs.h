#ifndef PIMIX_FS_TMPFS_H
#define PIMIX_FS_TMPFS_H

#include "fs/vfs.h"

// A file system kept in memory: names and attributes in the kernel heap, file contents in
// pages of the pool that are allocated as they are written.

// Makes an empty one, ready for vfs_mount().
struct mount *tmpfs_create(void);
// For mounting one by its name, "tmpfs".
extern const struct fs_type tmpfs_type;

// Gives an empty file in a tmpfs contents that stay where they are (in flash) for as long as
// nothing writes to the file; the first write copies them to the pool.
int tmpfs_set_rom(struct vnode *v, const void *data, size_t size);

#endif
