#ifndef PIMIX_FS_FAT_H
#define PIMIX_FS_FAT_H

#include "fs/vfs.h"

// The FAT file system as SD cards are sold with it and as a PC reads and writes it: FAT16 and
// FAT32, with long file names. Files have no owner there, no symbolic or hard links, and of
// their permissions only whether they may be written.

// For mounting one by its name, "vfat".
extern const struct fs_type fat_type;

#endif
