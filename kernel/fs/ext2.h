#ifndef PIMIX_FS_EXT2_H
#define PIMIX_FS_EXT2_H

#include "fs/vfs.h"

// The second extended file system, for the partition of the SD card that holds Pimix's files.
extern const struct fs_type ext2_type;
// The same with what ext4 adds, which can be read and not written. It has to be registered before
// ext2, which refuses such a file system aloud.
extern const struct fs_type ext4_type;

#endif
