#ifndef PIMIX_FS_BOOTFS_H
#define PIMIX_FS_BOOTFS_H

#include <stddef.h>
#include <stdint.h>

// The boot archive is what tools/mkbootfs makes of a directory: the files the system starts
// with, carried in the kernel image. Its layout, all little-endian:
//
//     "PMXBOOT1"; uint32 entries; uint32 size of the whole archive
//     for each entry: uint32 mode, uid, gid, size, offset of the data, offset of the name,
//                     time of last change, 0
//     the names, each ending in a zero byte, relative to the root and parents before children
//     the data, each file's starting at a multiple of 16; a symbolic link's is its target
#define BOOTFS_MAGIC "PMXBOOT1"

struct bootfs_entry {
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t size;
    uint32_t data;
    uint32_t name;
    uint32_t mtime;
    uint32_t unused;
};

// Makes every file, directory and link of the archive in the root file system, which must be
// a tmpfs; file contents stay in the archive until they are written to.
int bootfs_unpack(const uint8_t *archive, size_t size);

#endif
