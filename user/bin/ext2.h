#ifndef PIMIX_USER_BIN_EXT2_H
#define PIMIX_USER_BIN_EXT2_H

#include <stdint.h>

// The ext2 file system as it lies on a device, for mkfs.ext2 and fsck.ext2. Every number is
// little-endian, as the processors these programs are built for are, so the structures are
// read and written as they stand.

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "these programs read ext2's little-endian structures in place"
#endif

#define EXT2_MAGIC        0xef53
#define EXT2_SUPER_OFFSET 1024
#define EXT2_SUPER_SIZE   1024

#define EXT2_BAD_INO        1
#define EXT2_ROOT_INO       2
#define EXT2_BOOT_INO       5
#define EXT2_RESIZE_INO     7
#define EXT2_JOURNAL_INO    8
#define EXT2_OLD_FIRST_INO  11
#define EXT2_OLD_INODE_SIZE 128

#define EXT2_NDIR     12
#define EXT2_IND      12
#define EXT2_DIND     13
#define EXT2_TIND     14
#define EXT2_N_BLOCKS 15

#define EXT2_STATE_VALID 1
#define EXT2_STATE_ERROR 2

#define EXT2_OS_HURD 1

#define EXT2_COMPAT_DIR_PREALLOC  0x0001
#define EXT2_COMPAT_HAS_JOURNAL   0x0004
#define EXT2_COMPAT_EXT_ATTR      0x0008
#define EXT2_COMPAT_RESIZE_INODE  0x0010
#define EXT2_COMPAT_DIR_INDEX     0x0020
#define EXT2_INCOMPAT_FILETYPE    0x0002
#define EXT2_RO_COMPAT_SPARSE     0x0001
#define EXT2_RO_COMPAT_LARGE_FILE 0x0002

#define EXT2_INDEX_FL       0x00001000
#define EXT4_EXTENTS_FL     0x00080000
#define EXT4_INLINE_DATA_FL 0x10000000

#define EXT2_FT_UNKNOWN 0
#define EXT2_FT_REG     1
#define EXT2_FT_DIR     2
#define EXT2_FT_CHR     3
#define EXT2_FT_BLK     4
#define EXT2_FT_FIFO    5
#define EXT2_FT_SOCK    6
#define EXT2_FT_LNK     7

#define EXT2_S_IFMT  0170000
#define EXT2_S_IFREG 0100000
#define EXT2_S_IFDIR 0040000
#define EXT2_S_IFCHR 0020000
#define EXT2_S_IFBLK 0060000
#define EXT2_S_IFIFO 0010000
#define EXT2_S_IFSOCK 0140000
#define EXT2_S_IFLNK 0120000

#define EXT2_EA_MAGIC 0xea020000u

struct ext2_super {
    uint32_t inodes_count;
    uint32_t blocks_count;
    uint32_t r_blocks_count;
    uint32_t free_blocks_count;
    uint32_t free_inodes_count;
    uint32_t first_data_block;
    uint32_t log_block_size;
    uint32_t log_frag_size;
    uint32_t blocks_per_group;
    uint32_t frags_per_group;
    uint32_t inodes_per_group;
    uint32_t mtime;
    uint32_t wtime;
    uint16_t mnt_count;
    uint16_t max_mnt_count;
    uint16_t magic;
    uint16_t state;
    uint16_t errors;
    uint16_t minor_rev_level;
    uint32_t lastcheck;
    uint32_t checkinterval;
    uint32_t creator_os;
    uint32_t rev_level;
    uint16_t def_resuid;
    uint16_t def_resgid;
    uint32_t first_ino;
    uint16_t inode_size;
    uint16_t block_group_nr;
    uint32_t feature_compat;
    uint32_t feature_incompat;
    uint32_t feature_ro_compat;
    uint8_t uuid[16];
    char volume_name[16];
    char last_mounted[64];
    uint32_t algorithm_usage_bitmap;
    uint8_t prealloc_blocks;
    uint8_t prealloc_dir_blocks;
    uint16_t reserved_gdt_blocks;
    uint8_t journal_uuid[16];
    uint32_t journal_inum;
    uint32_t journal_dev;
    uint32_t last_orphan;
    uint32_t hash_seed[4];
    uint8_t def_hash_version;
    uint8_t pad[3];
    uint32_t default_mount_opts;
    uint32_t first_meta_bg;
    uint32_t mkfs_time;
    uint8_t reserved[756];
};

struct ext2_group {
    uint32_t block_bitmap;
    uint32_t inode_bitmap;
    uint32_t inode_table;
    uint16_t free_blocks_count;
    uint16_t free_inodes_count;
    uint16_t used_dirs_count;
    // these two are ext4's, and e2fsck wants them zero in ext2
    uint16_t flags;
    uint32_t reserved[2];
    uint16_t itable_unused;
    uint16_t checksum;
};

struct ext2_inode {
    uint16_t mode;
    uint16_t uid;
    uint32_t size;
    uint32_t atime;
    uint32_t ctime;
    uint32_t mtime;
    uint32_t dtime;
    uint16_t gid;
    uint16_t links_count;
    // in units of 512 bytes, whatever the size of a block
    uint32_t blocks;
    uint32_t flags;
    uint32_t osd1;
    uint32_t block[EXT2_N_BLOCKS];
    uint32_t generation;
    uint32_t file_acl;
    // the high half of a regular file's size
    uint32_t dir_acl;
    uint32_t faddr;
    uint8_t osd2[12];
};

struct ext2_dirent {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t name_len;
    uint8_t file_type;
    char name[];
};

struct ext2_ea_header {
    uint32_t magic;
    uint32_t refcount;
    uint32_t blocks;
    uint32_t hash;
};

_Static_assert(sizeof(struct ext2_super) == EXT2_SUPER_SIZE, "superblock layout");
_Static_assert(sizeof(struct ext2_group) == 32, "group descriptor layout");
_Static_assert(sizeof(struct ext2_inode) == EXT2_OLD_INODE_SIZE, "inode layout");

// The room an entry with a name of n bytes takes in a directory.
static inline unsigned ext2_dirent_size(unsigned n)
{
    return (8 + n + 3) & ~3u;
}

// Whether a group holds a copy of the superblock and the group descriptors: with the
// sparse_super feature only groups 0 and 1 and the powers of 3, 5 and 7 do.
static inline int ext2_group_has_super(const struct ext2_super *sb, uint32_t group)
{
    if (!(sb->feature_ro_compat & EXT2_RO_COMPAT_SPARSE) || group <= 1)
        return 1;
    for (uint32_t base = 3; base <= 7; base += 2) {
        uint32_t power = base;

        while (power < group)
            power *= base;
        if (power == group)
            return 1;
    }
    return 0;
}

#endif
