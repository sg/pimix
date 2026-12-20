#ifndef PIMIX_SYS_MOUNT_H
#define PIMIX_SYS_MOUNT_H

#include <pimix/abi.h>
#include <stdint.h>

#define MS_RDONLY  PIMIX_MS_RDONLY
#define MS_REMOUNT PIMIX_MS_REMOUNT
#define MS_BIND    PIMIX_MS_BIND

// The requests ioctl() takes on a block device; see <pimix/abi.h> for what each gives.
#define BLKGETSIZE64 PIMIX_BLKGETSIZE64
#define BLKSSZGET    PIMIX_BLKSSZGET
#define BLKRRPART    PIMIX_BLKRRPART
#define BLKFLSBUF    PIMIX_BLKFLSBUF

// What statfs() says of a file system; the counts are in blocks of f_bsize bytes.
struct statfs {
    uint32_t f_bsize;
    uint32_t f_flags;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    uint32_t f_namelen;
    // the kind of file system, as mount's -t takes it
    char f_fstypename[12];
};

// source is a block device, or with MS_BIND a directory; type may be NULL to have the kind
// of file system found out, and data is the text of any other options, or NULL.
int mount(const char *source, const char *target, const char *type, unsigned long flags, const void *data);
int umount(const char *target);
int statfs(const char *path, struct statfs *st);

#endif
