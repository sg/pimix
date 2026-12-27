#include "fs/ext2.h"

#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "block/bcache.h"
#include "block/block.h"
#include "core/crc.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/ktime.h"
#include "core/sched.h"
#include "fs/journal.h"

// The second extended file system, as Linux's mke2fs makes it and as its e2fsck checks it:
// revision 0 or 1, blocks of 1, 2 or 4 KB, with or without the file type in directory
// entries, sparse copies of the superblock and files of 2 GB and more.
//
// Of ext4, what "mke2fs -t ext4" makes can be read and not written: extents, descriptors of 64
// bytes, bitmaps and tables outside their group, and checksums, which are checked. A journal that
// was not written back, which ext3 may have too, is written back when the file system is mounted.
// None is kept here after that.
//
// The structures below are as they lie on the device, which is little-endian, as both the
// processors this is built for are. Every field is at a multiple of its own size in a block,
// and a block in the cache starts at a multiple of 512, so they are used in place.
//
// Each operation holds the file system's lock from start to end, and before it lets the lock
// go has put every inode it changed into the block cache. An inode in memory is therefore the
// same as its copy in the cache whenever the lock is free, and is simply forgotten when
// nothing refers to it any more.

#define MAGIC          0xef53
#define ROOT_INO       2
#define JOURNAL_INO    8
#define SUPER_SECTOR   2
#define GOOD_OLD_INODE 128
#define GOOD_OLD_FIRST 11
#define LINK_MAX       32000
#define NAME_MAX_LEN   255
#define FAST_LINK_MAX  60
#define HASH_SIZE      32

#define STATE_VALID 1
#define STATE_ERROR 2

#define COMPAT_HAS_JOURNAL    0x0004
#define INCOMPAT_FILETYPE     0x0002
#define INCOMPAT_RECOVER      0x0004
#define INCOMPAT_EXTENTS      0x0040
#define INCOMPAT_64BIT        0x0080
#define INCOMPAT_FLEX_BG      0x0200
#define INCOMPAT_CSUM_SEED    0x2000
#define RO_COMPAT_SPARSE      0x0001
#define RO_COMPAT_LARGE_FILE  0x0002
#define RO_COMPAT_GDT_CSUM    0x0010
#define RO_COMPAT_BIGALLOC    0x0200
#define RO_COMPAT_META_CSUM   0x0400

#define INCOMPAT_EXT2    (INCOMPAT_FILETYPE | INCOMPAT_RECOVER)
#define INCOMPAT_KNOWN   (INCOMPAT_EXT2 | INCOMPAT_EXTENTS | INCOMPAT_64BIT | INCOMPAT_FLEX_BG | INCOMPAT_CSUM_SEED)
#define RO_COMPAT_EXT2   (RO_COMPAT_SPARSE | RO_COMPAT_LARGE_FILE)
#define CHECKSUM_CRC32C  1

// set on a directory that has a hashed index, which is no longer right once an entry has
// been added or taken away by code that does not keep it
#define FLAG_INDEX 0x00001000
// the inode's fifteen numbers are the root of a tree of extents
#define FLAG_EXTENTS 0x00080000

#define EXTENT_MAGIC      0xf30a
#define EXTENT_DEPTH_MAX  5
// a longer extent has a place on the device that was never written, and is this much shorter
#define EXTENT_LEN_MAX    32768u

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
    uint8_t unused1[104];
    uint32_t journal_inum;
    uint8_t unused7[26];
    uint16_t desc_size;
    uint8_t unused2[80];
    uint32_t blocks_count_high;
    uint8_t unused3[33];
    uint8_t checksum_type;
    uint8_t unused4[210];
    uint32_t overhead_blocks;
    uint8_t unused5[36];
    uint32_t checksum_seed;
    uint8_t unused6[392];
    uint32_t checksum;
};

struct ext2_group {
    uint32_t block_bitmap;
    uint32_t inode_bitmap;
    uint32_t inode_table;
    uint16_t free_blocks_count;
    uint16_t free_inodes_count;
    uint16_t used_dirs_count;
    uint16_t flags;
    uint32_t reserved[2];
    uint16_t itable_unused;
    uint16_t checksum;
    // In descriptors of 64 bytes the upper halves of these numbers follow, which are all 0 with
    // less than 2^32 blocks.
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
    uint32_t block[15];
    uint32_t generation;
    uint32_t file_acl;
    // for a regular file, the upper half of its size
    uint32_t size_high;
    uint32_t faddr;
    uint16_t frag;
    uint16_t pad;
    uint16_t uid_high;
    uint16_t gid_high;
    uint16_t checksum_low;
    uint16_t reserved;
};

// What follows in inodes of 256 bytes, as far as extra_size says.
struct ext2_inode_more {
    uint16_t extra_size;
    uint16_t checksum_high;
    // two more bits for the seconds, and above them nanoseconds
    uint32_t ctime_extra;
    uint32_t mtime_extra;
    uint32_t atime_extra;
};

// A node of the tree of extents: this, and then its entries in the order of the blocks they
// begin with. A node on the device, unlike the one in the inode, has a checksum after the room
// for the last entry.
struct extent_head {
    uint16_t magic;
    uint16_t entries;
    uint16_t max;
    uint16_t depth;
    uint32_t generation;
};

// In a node of depth 0, a run of the file's blocks and where they are on the device.
struct extent {
    uint32_t block;
    uint16_t len;
    uint16_t start_high;
    uint32_t start;
};

// In any other, the node that has the entries from a block on.
struct extent_index {
    uint32_t block;
    uint32_t node;
    uint16_t node_high;
    uint16_t unused;
};

struct ext2_dirent {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t name_len;
    uint8_t file_type;
    char name[];
};

_Static_assert(sizeof(struct ext2_super) == 1024, "the superblock's fields are not where the device has them");
_Static_assert(sizeof(struct ext2_group) == 32, "a group's fields are not where the device has them");
_Static_assert(sizeof(struct ext2_inode) == 128, "an inode's fields are not where the device has them");
_Static_assert(offsetof(struct ext2_super, desc_size) == 0xfe && offsetof(struct ext2_super, journal_inum) == 0xe0 &&
                   offsetof(struct ext2_super, checksum_type) == 0x175 &&
                   offsetof(struct ext2_super, overhead_blocks) == 0x248 &&
                   offsetof(struct ext2_super, checksum_seed) == 0x270,
               "the superblock's fields are not where the device has them");
_Static_assert(sizeof(struct extent_head) == 12 && sizeof(struct extent) == 12 && sizeof(struct extent_index) == 12,
               "an extent's fields are not where the device has them");

struct enode {
    struct vnode v;
    struct enode *hash_next;
    // twelve blocks of the file, then a block of pointers to blocks, a block of pointers to
    // such blocks, and one a level further; or a short symbolic link's text
    uint32_t block[15];
    uint32_t blocks;
    uint32_t flags;
    uint32_t file_acl;
    // where a new block for this file is looked for first
    uint32_t goal;
    // what the checksums of the file's extents and entries begin with
    uint32_t seed;
    // the extent found last, since the next block asked for is most often in it too; run_start is
    // 0 for one that was never written
    uint32_t run_block;
    uint32_t run_len;
    uint32_t run_start;
};

struct ext2_fs {
    struct mount mount;
    struct mutex lock;
    struct blockdev *dev;
    uint32_t block_size;
    uint32_t sectors_per_block;
    uint32_t addr_per_block;
    uint32_t blocks_count;
    uint32_t inodes_count;
    uint32_t r_blocks;
    uint32_t first_data_block;
    uint32_t blocks_per_group;
    uint32_t inodes_per_group;
    uint32_t group_count;
    uint32_t inode_size;
    uint32_t desc_size;
    uint32_t first_ino;
    uint32_t overhead;
    uint32_t free_blocks;
    uint32_t free_inodes;
    uint64_t max_size;
    uint8_t has_filetype;
    // found marked as cleanly unmounted, which is what it is marked as again when it is
    uint8_t was_clean;
    // the device's count of lost writes when this last became writable
    uint32_t lost_before;
    uint8_t errors;
    // has features that allow reading by code that does not know them, and not writing
    uint8_t read_only_features;
    uint8_t has_extents;
    // which checksums there are: in all of the file system's records, or in descriptors alone
    uint8_t meta_csum;
    uint8_t gdt_csum;
    uint32_t seed;
    uint8_t uuid[16];
    struct enode *hash[HASH_SIZE];
};

static const struct vnode_ops ext2_ops;

static struct ext2_fs *fs_of(struct vnode *v)
{
    return (struct ext2_fs *)v->mount;
}

static struct enode *enode_of(struct vnode *v)
{
    return (struct enode *)v;
}

static void super_write(struct ext2_fs *fs, int clean);

// For something on the device that cannot be right: says so once, and lets nothing more be
// written, so that what is wrong is not built upon before fsck has seen it.
static int fs_error(struct ext2_fs *fs, const char *fmt, ...)
{
    char text[96];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (!fs->errors) {
        kprintf("%s: %s; the file system is now read-only and needs %s\n", fs->dev->name, text,
                fs->read_only_features ? "fsck.ext4" : "fsck.ext2");
        fs->errors = 1;
        if (!(fs->mount.flags & PIMIX_MS_RDONLY)) {
            super_write(fs, 0);
            fs->mount.flags |= PIMIX_MS_RDONLY;
        }
    }
    return -EIO;
}

// Blocks, groups and inodes on the device.

static int block_get(struct ext2_fs *fs, uint32_t block, int flags, struct buf *b)
{
    if (block < fs->first_data_block || block >= fs->blocks_count)
        return fs_error(fs, "block %u is outside the file system", (unsigned)block);
    return buf_get(fs->dev, block * fs->sectors_per_block, fs->sectors_per_block, flags, b);
}

static int group_checks(const struct ext2_fs *fs, uint32_t group, const struct ext2_group *g)
{
    static const uint8_t zeros[2];
    size_t before = offsetof(struct ext2_group, checksum), after = before + sizeof g->checksum;
    const uint8_t *raw = (const uint8_t *)g;
    uint16_t sum;

    if (fs->meta_csum) {
        uint32_t crc = crc32c(fs->seed, &group, sizeof group);

        crc = crc32c(crc, raw, before);
        crc = crc32c(crc, zeros, sizeof zeros);
        sum = (uint16_t)crc32c(crc, raw + after, fs->desc_size - after);
    } else if (fs->gdt_csum) {
        sum = crc16(0xffff, fs->uuid, sizeof fs->uuid);
        sum = crc16(sum, &group, sizeof group);
        sum = crc16(sum, raw, before);
        sum = crc16(sum, raw + after, fs->desc_size - after);
    } else {
        return 1;
    }
    return sum == g->checksum;
}

static int group_get(struct ext2_fs *fs, uint32_t group, struct buf *b, struct ext2_group **g)
{
    uint32_t per_block = fs->block_size / fs->desc_size;
    int err = block_get(fs, fs->first_data_block + 1 + group / per_block, BUF_READ, b);

    if (err)
        return err;
    *g = (struct ext2_group *)(b->data + group % per_block * fs->desc_size);
    if (!group_checks(fs, group, *g)) {
        buf_put(b);
        return fs_error(fs, "the descriptor of group %u has a wrong checksum", (unsigned)group);
    }
    return 0;
}

static uint32_t inode_seed(const struct ext2_fs *fs, uint32_t ino, const struct ext2_inode *raw)
{
    return crc32c(crc32c(fs->seed, &ino, sizeof ino), &raw->generation, sizeof raw->generation);
}

// The part of an inode after its first 128 bytes if that has a field which ends at `end`, or NULL.
static struct ext2_inode_more *inode_more(const struct ext2_fs *fs, struct ext2_inode *raw, size_t end)
{
    struct ext2_inode_more *more = (struct ext2_inode_more *)(raw + 1);

    return fs->inode_size > GOOD_OLD_INODE && more->extra_size >= end ? more : NULL;
}

#define MORE_WITH(fs, raw, field) \
    inode_more(fs, raw, offsetof(struct ext2_inode_more, field) + sizeof((struct ext2_inode_more *)0)->field)

static int inode_checks(const struct ext2_fs *fs, uint32_t ino, struct ext2_inode *raw)
{
    static const uint8_t zeros[2];
    const struct ext2_inode_more *more = MORE_WITH(fs, raw, checksum_high);
    const uint8_t *bytes = (const uint8_t *)raw;
    size_t low = offsetof(struct ext2_inode, checksum_low);
    size_t high = sizeof *raw + offsetof(struct ext2_inode_more, checksum_high);
    uint32_t crc;

    if (!fs->meta_csum)
        return 1;
    crc = crc32c(inode_seed(fs, ino, raw), bytes, low);
    crc = crc32c(crc, zeros, sizeof zeros);
    low += sizeof zeros;
    if (!more)
        return (uint16_t)crc32c(crc, bytes + low, fs->inode_size - low) == raw->checksum_low;
    crc = crc32c(crc, bytes + low, high - low);
    crc = crc32c(crc, zeros, sizeof zeros);
    high += sizeof zeros;
    crc = crc32c(crc, bytes + high, fs->inode_size - high);
    return crc == (raw->checksum_low | (uint32_t)more->checksum_high << 16);
}

static int inode_get(struct ext2_fs *fs, uint32_t ino, struct buf *b, struct ext2_inode **raw)
{
    struct ext2_group *g;
    uint32_t index, table;
    int err;

    if (ino < 1 || ino > fs->inodes_count)
        return fs_error(fs, "inode %u is outside the file system", (unsigned)ino);
    index = (ino - 1) % fs->inodes_per_group;
    err = group_get(fs, (ino - 1) / fs->inodes_per_group, b, &g);
    if (err)
        return err;
    table = g->inode_table;
    buf_put(b);
    err = block_get(fs, table + index * fs->inode_size / fs->block_size, BUF_READ, b);
    if (err)
        return err;
    *raw = (struct ext2_inode *)(b->data + index * fs->inode_size % fs->block_size);
    if (!inode_checks(fs, ino, *raw)) {
        buf_put(b);
        return fs_error(fs, "inode %u has a wrong checksum", (unsigned)ino);
    }
    return 0;
}

static uint32_t group_first_block(const struct ext2_fs *fs, uint32_t group)
{
    return fs->first_data_block + group * fs->blocks_per_group;
}

// The first clear bit among `count`, looked for from `from` to the end and then from the start.
static long find_clear(const uint8_t *bitmap, uint32_t count, uint32_t from)
{
    for (uint32_t tried = 0, bit = from < count ? from : 0; tried < count;) {
        // whole bytes that are full are passed over eight bits at a time
        if (bit % 8 == 0 && bitmap[bit / 8] == 0xff && count - bit >= 8) {
            tried += 8;
            bit += 8;
        } else {
            if (!(bitmap[bit / 8] & (1u << (bit % 8))))
                return (long)bit;
            tried++;
            bit++;
        }
        if (bit >= count)
            bit = 0;
    }
    return -1;
}

static int block_alloc(struct ext2_fs *fs, uint32_t goal, uint32_t *out)
{
    uint32_t group, bit;

    if (!fs->free_blocks)
        return -ENOSPC;
    if (goal < fs->first_data_block || goal >= fs->blocks_count)
        goal = fs->first_data_block;
    group = (goal - fs->first_data_block) / fs->blocks_per_group;
    bit = (goal - fs->first_data_block) % fs->blocks_per_group;

    for (uint32_t tried = 0; tried < fs->group_count; tried++, group = (group + 1) % fs->group_count, bit = 0) {
        struct buf gb, bb;
        struct ext2_group *g;
        uint32_t in_group = fs->blocks_count - group_first_block(fs, group);
        long found = -1;
        int err = group_get(fs, group, &gb, &g);

        if (err)
            return err;
        if (in_group > fs->blocks_per_group)
            in_group = fs->blocks_per_group;
        if (g->free_blocks_count) {
            err = block_get(fs, g->block_bitmap, BUF_READ, &bb);
            if (err) {
                buf_put(&gb);
                return err;
            }
            found = find_clear(bb.data, in_group, bit);
            if (found >= 0) {
                bb.data[found / 8] |= (uint8_t)(1u << (found % 8));
                buf_dirty(&bb, BUF_META);
                g->free_blocks_count--;
                buf_dirty(&gb, BUF_META);
            }
            buf_put(&bb);
        }
        buf_put(&gb);
        if (found >= 0) {
            fs->free_blocks--;
            *out = group_first_block(fs, group) + (uint32_t)found;
            return 0;
        }
    }
    return -ENOSPC;
}

static int block_free(struct ext2_fs *fs, uint32_t block)
{
    struct buf gb, bb;
    struct ext2_group *g;
    uint32_t group, bit;
    int err;

    if (block < fs->first_data_block || block >= fs->blocks_count)
        return fs_error(fs, "block %u, to be freed, is outside the file system", (unsigned)block);
    group = (block - fs->first_data_block) / fs->blocks_per_group;
    bit = (block - fs->first_data_block) % fs->blocks_per_group;
    err = group_get(fs, group, &gb, &g);
    if (err)
        return err;
    err = block_get(fs, g->block_bitmap, BUF_READ, &bb);
    if (!err) {
        if (!(bb.data[bit / 8] & (1u << (bit % 8)))) {
            err = fs_error(fs, "block %u, to be freed, is free already", (unsigned)block);
        } else {
            bb.data[bit / 8] &= (uint8_t)~(1u << (bit % 8));
            buf_dirty(&bb, BUF_META);
            g->free_blocks_count++;
            buf_dirty(&gb, BUF_META);
            fs->free_blocks++;
        }
        buf_put(&bb);
    }
    buf_put(&gb);
    return err;
}

// Takes a free inode: for a file, in its directory's group or the next that has one; for a
// directory, in the group with the most free blocks, which spreads directories over the
// device and leaves each room for its files.
static int inode_alloc(struct ext2_fs *fs, uint32_t dir_ino, int is_dir, uint32_t *out)
{
    uint32_t group = (dir_ino - 1) / fs->inodes_per_group;

    if (!fs->free_inodes)
        return -ENOSPC;
    if (is_dir) {
        uint32_t most = 0;

        for (uint32_t i = 0; i < fs->group_count; i++) {
            struct buf gb;
            struct ext2_group *g;
            int err = group_get(fs, i, &gb, &g);

            if (err)
                return err;
            if (g->free_inodes_count && g->free_blocks_count >= most) {
                most = g->free_blocks_count;
                group = i;
            }
            buf_put(&gb);
        }
    }
    for (uint32_t tried = 0; tried < fs->group_count; tried++, group = (group + 1) % fs->group_count) {
        struct buf gb, bb;
        struct ext2_group *g;
        long found = -1;
        int err = group_get(fs, group, &gb, &g);

        if (err)
            return err;
        if (g->free_inodes_count) {
            err = block_get(fs, g->inode_bitmap, BUF_READ, &bb);
            if (err) {
                buf_put(&gb);
                return err;
            }
            found = find_clear(bb.data, fs->inodes_per_group, 0);
            if (found >= 0) {
                bb.data[found / 8] |= (uint8_t)(1u << (found % 8));
                buf_dirty(&bb, BUF_META);
                g->free_inodes_count--;
                if (is_dir)
                    g->used_dirs_count++;
                buf_dirty(&gb, BUF_META);
            }
            buf_put(&bb);
        }
        buf_put(&gb);
        if (found >= 0) {
            fs->free_inodes--;
            *out = group * fs->inodes_per_group + (uint32_t)found + 1;
            return 0;
        }
    }
    return -ENOSPC;
}

static int inode_free(struct ext2_fs *fs, uint32_t ino, int is_dir)
{
    struct buf gb, bb;
    struct ext2_group *g;
    uint32_t bit = (ino - 1) % fs->inodes_per_group;
    int err = group_get(fs, (ino - 1) / fs->inodes_per_group, &gb, &g);

    if (err)
        return err;
    err = block_get(fs, g->inode_bitmap, BUF_READ, &bb);
    if (!err) {
        if (!(bb.data[bit / 8] & (1u << (bit % 8)))) {
            err = fs_error(fs, "inode %u, to be freed, is free already", (unsigned)ino);
        } else {
            bb.data[bit / 8] &= (uint8_t)~(1u << (bit % 8));
            buf_dirty(&bb, BUF_META);
            g->free_inodes_count++;
            if (is_dir && g->used_dirs_count)
                g->used_dirs_count--;
            buf_dirty(&gb, BUF_META);
            fs->free_inodes++;
        }
        buf_put(&bb);
    }
    buf_put(&gb);
    return err;
}

// Inodes in memory.

// Whether the fifteen numbers in the inode are places on the device: not for a device or a
// FIFO, nor for a symbolic link short enough to be kept where those numbers would be.
static int has_blocks(const struct ext2_fs *fs, const struct enode *e)
{
    if (S_ISREG(e->v.mode) || S_ISDIR(e->v.mode))
        return 1;
    return S_ISLNK(e->v.mode) && e->blocks > (e->file_acl ? fs->sectors_per_block : 0);
}

// Seconds since 1970 have 32 bits without a sign in inodes that hold no more, which is how they are
// written here, and with the two bits that ext4 adds they count from what has a sign.
static int64_t time_from(uint32_t seconds, const uint32_t *extra)
{
    return extra ? (int64_t)(int32_t)seconds + ((int64_t)(*extra & 3) << 32) : (int64_t)seconds;
}

static void time_to(uint32_t *seconds, uint32_t *extra, int64_t time)
{
    // a time that has not changed keeps its nanoseconds
    if (time_from(*seconds, extra) == time)
        return;
    *seconds = (uint32_t)time;
    if (extra)
        *extra = (uint32_t)((time - (int32_t)*seconds) >> 32) & 3;
}

static void enode_fill(struct ext2_fs *fs, struct enode *e, uint32_t ino, struct ext2_inode *raw)
{
    struct ext2_inode_more *more = MORE_WITH(fs, raw, atime_extra);

    vnode_init(&e->v, &ext2_ops, &fs->mount, raw->mode);
    e->v.ino = ino;
    e->v.uid = raw->uid | (uint32_t)raw->uid_high << 16;
    e->v.gid = raw->gid | (uint32_t)raw->gid_high << 16;
    e->v.nlink = raw->links_count;
    e->v.size = raw->size;
    if (S_ISREG(raw->mode))
        e->v.size |= (uint64_t)raw->size_high << 32;
    e->v.atime = time_from(raw->atime, more ? &more->atime_extra : NULL);
    e->v.mtime = time_from(raw->mtime, more ? &more->mtime_extra : NULL);
    e->v.ctime = time_from(raw->ctime, more ? &more->ctime_extra : NULL);
    memcpy(e->block, raw->block, sizeof e->block);
    e->blocks = raw->blocks;
    e->flags = raw->flags;
    e->file_acl = raw->file_acl;
    if (S_ISCHR(raw->mode) || S_ISBLK(raw->mode))
        e->v.rdev = raw->block[0] ? raw->block[0] : raw->block[1];
    e->goal = group_first_block(fs, (ino - 1) / fs->inodes_per_group);
    if (fs->meta_csum)
        e->seed = inode_seed(fs, ino, raw);
}

// Reads an inode for the use of one operation alone, without making it known to the rest.
static int enode_load(struct ext2_fs *fs, uint32_t ino, struct enode *e)
{
    struct buf b;
    struct ext2_inode *raw = NULL;
    int err = inode_get(fs, ino, &b, &raw);

    if (err)
        return err;
    memset(e, 0, sizeof *e);
    enode_fill(fs, e, ino, raw);
    buf_put(&b);
    return 0;
}

// Gives the one enode there is for an inode, with a reference; the caller must not put it
// while it holds the lock, since the last put takes the lock itself.
static int iget(struct ext2_fs *fs, uint32_t ino, struct enode **out)
{
    struct enode *e;
    int err;

    for (e = fs->hash[ino % HASH_SIZE]; e; e = e->hash_next) {
        if (e->v.ino == ino) {
            vnode_ref(&e->v);
            *out = e;
            return 0;
        }
    }
    e = kmalloc(sizeof *e);
    if (!e)
        return -ENOMEM;
    err = enode_load(fs, ino, e);
    if (!err && !e->v.mode)
        err = fs_error(fs, "inode %u is in a directory and is not in use", (unsigned)ino);
    if (!err && (e->flags & FLAG_EXTENTS) && !fs->has_extents)
        err = fs_error(fs, "inode %u has extents, which the superblock says are not used", (unsigned)ino);
    if (err) {
        kfree(e);
        return err;
    }
    e->hash_next = fs->hash[ino % HASH_SIZE];
    fs->hash[ino % HASH_SIZE] = e;
    vnode_ref(&e->v);
    *out = e;
    return 0;
}

static void unhash(struct ext2_fs *fs, struct enode *e)
{
    struct enode **at = &fs->hash[e->v.ino % HASH_SIZE];

    while (*at != e)
        at = &(*at)->hash_next;
    *at = e->hash_next;
}

// Puts an inode as it is in memory into its place in the block cache.
static int inode_write(struct ext2_fs *fs, struct enode *e)
{
    struct buf b;
    struct ext2_inode *raw = NULL;
    struct ext2_inode_more *more;
    int err = inode_get(fs, e->v.ino, &b, &raw);

    if (err)
        return err;
    more = MORE_WITH(fs, raw, atime_extra);
    raw->mode = (uint16_t)e->v.mode;
    raw->uid = (uint16_t)e->v.uid;
    raw->uid_high = (uint16_t)(e->v.uid >> 16);
    raw->gid = (uint16_t)e->v.gid;
    raw->gid_high = (uint16_t)(e->v.gid >> 16);
    raw->links_count = (uint16_t)e->v.nlink;
    raw->size = (uint32_t)e->v.size;
    if (S_ISREG(e->v.mode))
        raw->size_high = (uint32_t)(e->v.size >> 32);
    time_to(&raw->atime, more ? &more->atime_extra : NULL, e->v.atime);
    time_to(&raw->mtime, more ? &more->mtime_extra : NULL, e->v.mtime);
    time_to(&raw->ctime, more ? &more->ctime_extra : NULL, e->v.ctime);
    if (S_ISCHR(e->v.mode) || S_ISBLK(e->v.mode)) {
        memset(raw->block, 0, sizeof raw->block);
        raw->block[0] = e->v.rdev;
    } else {
        memcpy(raw->block, e->block, sizeof raw->block);
    }
    raw->blocks = e->blocks;
    raw->flags = e->flags;
    raw->file_acl = e->file_acl;
    buf_dirty(&b, BUF_META);
    buf_put(&b);
    return 0;
}

// The blocks of a file.

// The way to block n of a file through the inode's numbers and the blocks of pointers under
// them: how many steps there are, or 0 if a file cannot have that many blocks.
static int block_path(const struct ext2_fs *fs, uint64_t n, uint32_t path[4])
{
    uint64_t per = fs->addr_per_block;

    if (n < 12) {
        path[0] = (uint32_t)n;
        return 1;
    }
    n -= 12;
    if (n < per) {
        path[0] = 12;
        path[1] = (uint32_t)n;
        return 2;
    }
    n -= per;
    if (n < per * per) {
        path[0] = 13;
        path[1] = (uint32_t)(n / per);
        path[2] = (uint32_t)(n % per);
        return 3;
    }
    n -= per * per;
    if (n < per * per * per) {
        path[0] = 14;
        path[1] = (uint32_t)(n / (per * per));
        path[2] = (uint32_t)(n / per % per);
        path[3] = (uint32_t)(n % per);
        return 4;
    }
    return 0;
}

// Whether a node of the tree of extents, with room for `room` entries, can be what it should be.
// It is asked at every use, since this and not the checksum keeps a search inside the node.
static int extent_node_right(const struct extent_head *h, uint32_t room, uint32_t depth)
{
    return h->magic == EXTENT_MAGIC && h->max <= room && h->entries <= h->max && h->depth == depth &&
           (h->entries || !depth);
}

static int extent_node_get(struct ext2_fs *fs, const struct enode *e, uint32_t block, uint32_t depth, struct buf *b)
{
    uint32_t room = (fs->block_size - sizeof(struct extent_head)) / sizeof(struct extent), size;
    const struct extent_head *h;
    int err = block_get(fs, block, BUF_READ, b);

    if (err)
        return err;
    h = (const struct extent_head *)b->data;
    if (!extent_node_right(h, room, depth)) {
        buf_put(b);
        return fs_error(fs, "inode %u has a block of extents that cannot be right", (unsigned)e->v.ino);
    }
    size = sizeof *h + h->max * (uint32_t)sizeof(struct extent);
    if (fs->meta_csum && !buf_checked(b)) {
        if (size > fs->block_size - 4 || crc32c(e->seed, b->data, size) != *(const uint32_t *)(b->data + size)) {
            buf_put(b);
            return fs_error(fs, "inode %u has a block of extents with a wrong checksum", (unsigned)e->v.ino);
        }
        buf_set_checked(b);
    }
    return 0;
}

// The same as bmap() below, for a file whose blocks are given by extents.
static int extent_map(struct ext2_fs *fs, struct enode *e, uint64_t n, uint32_t *out)
{
    // a copy, since the inode's numbers may not be looked at as anything but numbers
    struct {
        struct extent_head h;
        struct extent entry[4];
    } root;
    const struct extent_head *h = &root.h;
    uint32_t depth;
    struct buf b;
    int held = 0, err = 0;

    _Static_assert(sizeof root == sizeof e->block, "the root of a tree of extents fills the inode's numbers");
    *out = 0;
    if (n > UINT32_MAX)
        return -EFBIG;
    if (n - e->run_block < e->run_len) {
        *out = e->run_start ? e->run_start + ((uint32_t)n - e->run_block) : 0;
        return 0;
    }
    memcpy(&root, e->block, sizeof root);
    depth = root.h.depth;
    if (depth > EXTENT_DEPTH_MAX || !extent_node_right(h, 4, depth))
        return fs_error(fs, "inode %u has extents that cannot be right", (unsigned)e->v.ino);

    for (;;) {
        // entries of both kinds begin with the block they start from
        const struct extent *entry = (const struct extent *)(h + 1);
        uint32_t from = 0, to = h->entries;

        // the last entry that does not begin after n is the one before `to`
        while (from < to) {
            uint32_t middle = (from + to) / 2;

            if (entry[middle].block <= n)
                from = middle + 1;
            else
                to = middle;
        }
        if (!to)
            break;
        if (!depth) {
            uint32_t len, start;

            entry += to - 1;
            len = entry->len > EXTENT_LEN_MAX ? entry->len - EXTENT_LEN_MAX : entry->len;
            start = entry->start;
            if (!len || entry->start_high || start <= fs->first_data_block || start >= fs->blocks_count ||
                len > fs->blocks_count - start || entry->block + (len - 1) < entry->block) {
                err = fs_error(fs, "inode %u has an extent that cannot be right", (unsigned)e->v.ino);
            } else if (n - entry->block < len) {
                e->run_block = entry->block;
                e->run_len = len;
                e->run_start = entry->len > EXTENT_LEN_MAX ? 0 : start;
                *out = e->run_start ? start + ((uint32_t)n - entry->block) : 0;
            }
            break;
        }
        const struct extent_index *index = (const struct extent_index *)(h + 1) + (to - 1);
        uint32_t node = index->node;

        if (index->node_high)
            err = fs_error(fs, "inode %u has extents outside the file system", (unsigned)e->v.ino);
        if (held)
            buf_put(&b);
        held = 0;
        if (!err)
            err = extent_node_get(fs, e, node, --depth, &b);
        if (err)
            break;
        held = 1;
        h = (const struct extent_head *)b.data;
    }
    if (held)
        buf_put(&b);
    return err;
}

// Finds where block n of a file is on the device, giving 0 for one that was never written.
// With create, such a block is given a place, and *fresh says that it was: what is in the
// block on the device is then left over from something else.
static int bmap(struct ext2_fs *fs, struct enode *e, uint64_t n, int create, uint32_t *out, int *fresh)
{
    uint32_t path[4] = { 0 };
    int depth = block_path(fs, n, path);
    uint32_t *slot = &e->block[path[0]];
    struct buf b;
    int held = 0, err = 0;

    if (e->flags & FLAG_EXTENTS)
        return create ? -EROFS : extent_map(fs, e, n, out);
    *out = 0;
    if (!depth)
        return -EFBIG;
    for (int level = 1;; level++) {
        uint32_t block = *slot;

        if (!block) {
            if (!create)
                break;
            err = block_alloc(fs, e->goal, &block);
            if (err)
                break;
            e->goal = block + 1;
            if (level < depth) {
                // a new block of pointers leads nowhere yet
                struct buf fresh_block;

                err = block_get(fs, block, 0, &fresh_block);
                if (err) {
                    block_free(fs, block);
                    break;
                }
                memset(fresh_block.data, 0, fs->block_size);
                buf_dirty(&fresh_block, BUF_META);
                buf_put(&fresh_block);
            } else if (fresh) {
                *fresh = 1;
            }
            *slot = block;
            if (held)
                buf_dirty(&b, BUF_META);
            e->blocks += fs->sectors_per_block;
        }
        if (held) {
            buf_put(&b);
            held = 0;
        }
        if (level == depth) {
            *out = block;
            break;
        }
        err = block_get(fs, block, BUF_READ, &b);
        if (err)
            break;
        held = 1;
        slot = (uint32_t *)b.data + path[level];
    }
    if (held)
        buf_put(&b);
    return err;
}

// Frees those blocks under *slot that hold blocks of the file numbered `keep` or more, and
// the blocks of pointers that are then left with nothing to point to. `level` is the number
// of blocks of pointers between *slot and the file's own blocks, and `base` the number of the
// first of those that *slot leads to.
static int shrink(struct ext2_fs *fs, struct enode *e, uint32_t *slot, int level, uint64_t base, uint64_t keep,
                  int *changed)
{
    uint64_t span = 1;
    int err = 0;

    for (int i = 0; i < level; i++)
        span *= fs->addr_per_block;
    if (!*slot || base + span <= keep)
        return 0;
    if (level) {
        struct buf b;
        uint32_t *pointers;
        int below = 0;

        err = block_get(fs, *slot, BUF_READ, &b);
        if (err)
            return err;
        pointers = (uint32_t *)b.data;
        for (uint32_t i = 0; i < fs->addr_per_block && !err; i++)
            err = shrink(fs, e, &pointers[i], level - 1, base + i * (span / fs->addr_per_block), keep, &below);
        if (below)
            buf_dirty(&b, BUF_META);
        buf_put(&b);
        if (err || base < keep)
            return err;
    }
    err = block_free(fs, *slot);
    *slot = 0;
    *changed = 1;
    if (e->blocks >= fs->sectors_per_block)
        e->blocks -= fs->sectors_per_block;
    return err;
}

// Cuts a file's blocks down to the first `keep` of them.
static int shrink_to(struct ext2_fs *fs, struct enode *e, uint64_t keep)
{
    uint64_t per = fs->addr_per_block, base = 12;
    int changed = 0, err = 0;

    for (uint32_t i = 0; i < 12 && !err; i++)
        err = shrink(fs, e, &e->block[i], 0, i, keep, &changed);
    for (int level = 1; level <= 3 && !err; level++) {
        uint64_t span = level == 1 ? per : level == 2 ? per * per : per * per * per;

        err = shrink(fs, e, &e->block[11 + level], level, base, keep, &changed);
        base += span;
    }
    return err;
}

// Directories.

static uint32_t entry_size(unsigned name_len)
{
    return (8 + name_len + 3) & ~3u;
}

static uint8_t type_code(uint32_t mode)
{
    switch (mode & S_IFMT) {
    case S_IFREG: return 1;
    case S_IFDIR: return 2;
    case S_IFCHR: return 3;
    case S_IFBLK: return 4;
    case S_IFIFO: return 5;
    case S_IFSOCK: return 6;
    case S_IFLNK: return 7;
    default: return 0;
    }
}

static uint8_t dirent_type(uint8_t code)
{
    static const uint8_t types[8] = { 0, PIMIX_DT_REG, PIMIX_DT_DIR, PIMIX_DT_CHR, PIMIX_DT_BLK, PIMIX_DT_FIFO, 12,
                                      PIMIX_DT_LNK };

    return code < 8 ? types[code] : 0;
}

// What one of the calls below was looking for in a directory, and where it found it.
struct dir_place {
    struct buf buf;
    struct ext2_dirent *entry;
    // the entry before it in the same block, or NULL
    struct ext2_dirent *before;
};

// Steps through the entries of one block of a directory, which is held in `b`; gives the next
// entry, NULL at the end of the block, or an error for an entry that cannot be right.
static int next_entry(struct ext2_fs *fs, const struct enode *dir, const struct buf *b, uint32_t *offset,
                      struct ext2_dirent **out)
{
    struct ext2_dirent *d = (struct ext2_dirent *)(b->data + *offset);

    *out = NULL;
    if (*offset >= fs->block_size)
        return 0;
    if (d->rec_len < 8 || d->rec_len % 4 || d->rec_len > fs->block_size - *offset || d->name_len + 8u > d->rec_len)
        return fs_error(fs, "directory %u has an entry that cannot be right", (unsigned)dir->v.ino);
    *offset += d->rec_len;
    *out = d;
    return 0;
}

// Whether a block of a directory agrees with its checksum, which is in an entry of its last twelve
// bytes that is not in use or, for a block of the directory's index, after the room for the index.
static int dir_block_checks(const struct ext2_fs *fs, const struct enode *dir, const uint8_t *data)
{
    static const uint8_t zeros[4];
    const struct ext2_dirent *first = (const struct ext2_dirent *)data;
    const struct ext2_dirent *second = (const struct ext2_dirent *)(data + 12);
    const struct ext2_dirent *last = (const struct ext2_dirent *)(data + fs->block_size - 12);
    uint32_t at = 0, crc;

    // an index is hidden behind an entry that seems to fill the block, after "." in the first one
    if (first->rec_len == fs->block_size)
        at = 8;
    else if (first->rec_len == 12 && second->rec_len == fs->block_size - 12 && !*(const uint32_t *)(data + 24) &&
             data[29] == 8)
        at = 32;
    if (at) {
        const uint16_t *counts = (const uint16_t *)(data + at);
        uint32_t limit = counts[0], count = counts[1], end = at + limit * 8;

        if (count > limit || end > fs->block_size - 8)
            return 0;
        crc = crc32c(dir->seed, data, at + count * 8);
        crc = crc32c(crc, data + end, 4);
        return crc32c(crc, zeros, sizeof zeros) == *(const uint32_t *)(data + end + 4);
    }
    return !last->inode && last->rec_len == 12 && !last->name_len && last->file_type == 0xde &&
           crc32c(dir->seed, data, fs->block_size - 12) == *(const uint32_t *)last->name;
}

// Holds block n of a directory in `b`, or sets b->data to NULL if there is none.
static int dir_block_get(struct ext2_fs *fs, struct enode *dir, uint64_t n, struct buf *b)
{
    uint32_t block;
    int err = bmap(fs, dir, n, 0, &block, NULL);

    b->data = NULL;
    if (err || !block)
        return err;
    err = block_get(fs, block, BUF_READ, b);
    if (err || !fs->meta_csum || buf_checked(b))
        return err;
    if (!dir_block_checks(fs, dir, b->data)) {
        buf_put(b);
        return fs_error(fs, "directory %u has a block with a wrong checksum", (unsigned)dir->v.ino);
    }
    buf_set_checked(b);
    return 0;
}

// Looks for a name in a directory. If it is there, 0 is returned and `place`, if given, holds
// its block, which the caller must put; if not, -ENOENT.
static int dir_find(struct ext2_fs *fs, struct enode *dir, const char *name, uint32_t *ino, struct dir_place *place)
{
    size_t len = strlen(name);
    uint64_t blocks = dir->v.size / fs->block_size;

    for (uint64_t n = 0; n < blocks; n++) {
        struct buf b;
        struct ext2_dirent *d, *before = NULL;
        uint32_t offset = 0;
        int err = dir_block_get(fs, dir, n, &b);

        if (err)
            return err;
        if (!b.data)
            continue;
        while (!(err = next_entry(fs, dir, &b, &offset, &d)) && d) {
            if (d->inode && d->name_len == len && memcmp(d->name, name, len) == 0) {
                if (ino)
                    *ino = d->inode;
                if (place) {
                    place->buf = b;
                    place->entry = d;
                    place->before = before;
                } else {
                    buf_put(&b);
                }
                return 0;
            }
            before = d;
        }
        buf_put(&b);
        if (err)
            return err;
    }
    return -ENOENT;
}

static void dir_changed(struct enode *dir)
{
    dir->v.mtime = dir->v.ctime = ktime_seconds();
    dir->flags &= ~(uint32_t)FLAG_INDEX;
}

static void entry_set(const struct ext2_fs *fs, struct ext2_dirent *d, const char *name, uint32_t ino, uint32_t mode)
{
    size_t len = strlen(name);

    d->inode = ino;
    d->name_len = (uint8_t)len;
    d->file_type = fs->has_filetype ? type_code(mode) : 0;
    memcpy(d->name, name, len);
}

// Adds a name to a directory: in the room left over after an entry, in an entry that is not
// in use, or in a new block. The caller writes the directory's inode.
static int dir_add(struct ext2_fs *fs, struct enode *dir, const char *name, uint32_t ino, uint32_t mode)
{
    uint32_t needed = entry_size((unsigned)strlen(name)), block;
    uint64_t blocks = dir->v.size / fs->block_size;
    struct buf b;
    int err, fresh = 0;

    for (uint64_t n = 0; n < blocks; n++) {
        struct ext2_dirent *d;
        uint32_t offset = 0;

        err = dir_block_get(fs, dir, n, &b);
        if (err)
            return err;
        if (!b.data)
            continue;
        while (!(err = next_entry(fs, dir, &b, &offset, &d)) && d) {
            uint32_t used = d->inode ? entry_size(d->name_len) : 0;

            if (d->rec_len - used < needed)
                continue;
            if (used) {
                // the new entry takes what the one before it leaves of its room
                struct ext2_dirent *after = (struct ext2_dirent *)((uint8_t *)d + used);

                after->rec_len = (uint16_t)(d->rec_len - used);
                d->rec_len = (uint16_t)used;
                d = after;
            }
            entry_set(fs, d, name, ino, mode);
            buf_dirty(&b, BUF_META);
            buf_put(&b);
            dir_changed(dir);
            return 0;
        }
        buf_put(&b);
        if (err)
            return err;
    }

    err = bmap(fs, dir, blocks, 1, &block, &fresh);
    if (err)
        return err;
    err = block_get(fs, block, 0, &b);
    if (err)
        return err;
    memset(b.data, 0, fs->block_size);
    ((struct ext2_dirent *)b.data)->rec_len = (uint16_t)fs->block_size;
    entry_set(fs, (struct ext2_dirent *)b.data, name, ino, mode);
    buf_dirty(&b, BUF_META);
    buf_put(&b);
    dir->v.size += fs->block_size;
    dir_changed(dir);
    return 0;
}

// Takes a name out of a directory, by giving its room to the entry before it or, for the
// first entry of a block, by marking it as not in use.
static int dir_remove(struct ext2_fs *fs, struct enode *dir, const char *name)
{
    struct dir_place place;
    int err = dir_find(fs, dir, name, NULL, &place);

    if (err)
        return err;
    if (place.before)
        place.before->rec_len = (uint16_t)(place.before->rec_len + place.entry->rec_len);
    else
        place.entry->inode = 0;
    buf_dirty(&place.buf, BUF_META);
    buf_put(&place.buf);
    dir_changed(dir);
    return 0;
}

// Makes a name that is in a directory lead to another inode.
static int dir_set(struct ext2_fs *fs, struct enode *dir, const char *name, uint32_t ino, uint32_t mode)
{
    struct dir_place place;
    int err = dir_find(fs, dir, name, NULL, &place);

    if (err)
        return err;
    place.entry->inode = ino;
    place.entry->file_type = fs->has_filetype ? type_code(mode) : 0;
    buf_dirty(&place.buf, BUF_META);
    buf_put(&place.buf);
    dir_changed(dir);
    return 0;
}

// 1 if a directory holds nothing but "." and "..", 0 if it holds more, or an error.
static int dir_empty(struct ext2_fs *fs, struct enode *dir)
{
    uint64_t blocks = dir->v.size / fs->block_size;

    for (uint64_t n = 0; n < blocks; n++) {
        struct buf b;
        struct ext2_dirent *d;
        uint32_t offset = 0;
        int err = dir_block_get(fs, dir, n, &b), full = 0;

        if (err)
            return err;
        if (!b.data)
            continue;
        while (!(err = next_entry(fs, dir, &b, &offset, &d)) && d && !full) {
            if (d->inode && !(d->name[0] == '.' && (d->name_len == 1 || (d->name_len == 2 && d->name[1] == '.'))))
                full = 1;
        }
        buf_put(&b);
        if (err || full)
            return err ? err : 0;
    }
    return 1;
}

// Whether the directory `below` is the inode `ino` or lies somewhere under it, found by
// going up from it to the root.
static int is_under(struct ext2_fs *fs, struct enode *below, uint32_t ino)
{
    struct enode step;
    uint32_t at = below->v.ino, parent;
    int err;

    // more steps than there are inodes would be a loop, which only a damaged device has
    for (uint32_t steps = 0; steps <= fs->inodes_count; steps++) {
        if (at == ino)
            return 1;
        if (at == ROOT_INO)
            return 0;
        if (at == below->v.ino) {
            err = dir_find(fs, below, "..", &parent, NULL);
        } else {
            err = enode_load(fs, at, &step);
            if (!err)
                err = dir_find(fs, &step, "..", &parent, NULL);
        }
        if (err)
            return err;
        at = parent;
    }
    return fs_error(fs, "the directories above %u lead back to themselves", (unsigned)below->v.ino);
}

// The operations on files and directories.

static int ext2_lookup(struct vnode *dir_v, const char *name, struct vnode **out)
{
    struct ext2_fs *fs = fs_of(dir_v);
    struct enode *e = NULL;
    uint32_t ino;
    int err;

    if (strlen(name) > NAME_MAX_LEN)
        return -ENAMETOOLONG;
    mutex_lock(&fs->lock);
    err = dir_find(fs, enode_of(dir_v), name, &ino, NULL);
    if (!err)
        err = iget(fs, ino, &e);
    mutex_unlock(&fs->lock);
    if (!err)
        *out = &e->v;
    return err;
}

// Makes an inode for something new, with one reference and no name yet.
static int enode_new(struct ext2_fs *fs, struct enode *dir, uint32_t mode, uint32_t rdev, struct enode **out)
{
    struct enode *e = kzalloc(sizeof *e);
    struct buf b;
    struct ext2_inode *raw;
    uint32_t ino;
    int err;

    if (!e)
        return -ENOMEM;
    err = inode_alloc(fs, dir->v.ino, S_ISDIR(mode), &ino);
    if (!err) {
        err = inode_get(fs, ino, &b, &raw);
        if (err)
            inode_free(fs, ino, S_ISDIR(mode));
    }
    if (err) {
        kfree(e);
        return err;
    }
    // whatever the inode was used for last is of no account, the part after the fields known
    // here included, and the number that tells its uses apart moves on
    uint32_t generation = raw->generation + 1;
    memset(raw, 0, fs->inode_size);
    raw->generation = generation;
    buf_dirty(&b, BUF_META);
    buf_put(&b);

    vnode_init(&e->v, &ext2_ops, &fs->mount, mode);
    e->v.ino = ino;
    e->v.nlink = 1;
    e->v.rdev = rdev;
    // a directory with the set-group-ID bit gives its group to what is made in it
    if (dir->v.mode & S_ISGID) {
        e->v.gid = dir->v.gid;
        if (S_ISDIR(mode))
            e->v.mode |= S_ISGID;
    }
    e->goal = group_first_block(fs, (ino - 1) / fs->inodes_per_group);
    e->hash_next = fs->hash[ino % HASH_SIZE];
    fs->hash[ino % HASH_SIZE] = e;
    vnode_ref(&e->v);
    *out = e;
    return 0;
}

static int ext2_create(struct vnode *dir_v, const char *name, uint32_t mode, uint32_t rdev, struct vnode **out)
{
    struct ext2_fs *fs = fs_of(dir_v);
    struct enode *dir = enode_of(dir_v), *e = NULL;
    int err;

    if (strlen(name) > NAME_MAX_LEN)
        return -ENAMETOOLONG;
    if (S_ISDIR(mode) || S_ISLNK(mode))
        return -EINVAL;
    mutex_lock(&fs->lock);
    // a directory that has been removed takes nothing new
    err = dir->v.nlink ? dir_find(fs, dir, name, NULL, NULL) : -ENOENT;
    err = err == -ENOENT && dir->v.nlink ? 0 : err ? err : -EEXIST;
    if (!err)
        err = enode_new(fs, dir, mode, rdev, &e);
    if (!err) {
        err = dir_add(fs, dir, name, e->v.ino, mode);
        // without a name the new inode is freed when it is put, below
        if (err)
            e->v.nlink = 0;
        else
            inode_write(fs, e);
        inode_write(fs, dir);
    }
    mutex_unlock(&fs->lock);
    if (err)
        vnode_put(e ? &e->v : NULL);
    else
        *out = &e->v;
    return err;
}

static int ext2_mkdir(struct vnode *dir_v, const char *name, uint32_t mode)
{
    struct ext2_fs *fs = fs_of(dir_v);
    struct enode *dir = enode_of(dir_v), *e = NULL;
    struct buf b;
    uint32_t block;
    int err, fresh;

    if (strlen(name) > NAME_MAX_LEN)
        return -ENAMETOOLONG;
    mutex_lock(&fs->lock);
    err = dir->v.nlink ? dir_find(fs, dir, name, NULL, NULL) : -ENOENT;
    err = err == -ENOENT && dir->v.nlink ? 0 : err ? err : -EEXIST;
    if (!err && dir->v.nlink >= LINK_MAX)
        err = -EMLINK;
    if (!err)
        err = enode_new(fs, dir, S_IFDIR | (mode & 07777), 0, &e);
    if (!err) {
        err = bmap(fs, e, 0, 1, &block, &fresh);
        if (!err)
            err = block_get(fs, block, 0, &b);
        if (!err) {
            struct ext2_dirent *d = (struct ext2_dirent *)b.data;

            memset(b.data, 0, fs->block_size);
            d->rec_len = 12;
            entry_set(fs, d, ".", e->v.ino, S_IFDIR);
            d = (struct ext2_dirent *)(b.data + 12);
            d->rec_len = (uint16_t)(fs->block_size - 12);
            entry_set(fs, d, "..", dir->v.ino, S_IFDIR);
            buf_dirty(&b, BUF_META);
            buf_put(&b);
            e->v.size = fs->block_size;
            e->v.nlink = 2;
            err = dir_add(fs, dir, name, e->v.ino, S_IFDIR);
        }
        if (err) {
            e->v.nlink = 0;
        } else {
            dir->v.nlink++;
            inode_write(fs, e);
        }
        inode_write(fs, dir);
    }
    mutex_unlock(&fs->lock);
    vnode_put(e ? &e->v : NULL);
    return err;
}

static int ext2_unlink(struct vnode *dir_v, const char *name)
{
    struct ext2_fs *fs = fs_of(dir_v);
    struct enode *dir = enode_of(dir_v), *e = NULL;
    uint32_t ino;
    int err;

    mutex_lock(&fs->lock);
    err = dir_find(fs, dir, name, &ino, NULL);
    if (!err)
        err = iget(fs, ino, &e);
    if (!err && S_ISDIR(e->v.mode))
        err = -EISDIR;
    if (!err)
        err = dir_remove(fs, dir, name);
    if (!err) {
        if (e->v.nlink)
            e->v.nlink--;
        e->v.ctime = ktime_seconds();
        inode_write(fs, e);
        inode_write(fs, dir);
    }
    mutex_unlock(&fs->lock);
    // the file's blocks are freed by this if it was its last name and nothing has it open
    vnode_put(e ? &e->v : NULL);
    return err;
}

static int ext2_rmdir(struct vnode *dir_v, const char *name)
{
    struct ext2_fs *fs = fs_of(dir_v);
    struct enode *dir = enode_of(dir_v), *e = NULL;
    uint32_t ino;
    int err;

    mutex_lock(&fs->lock);
    err = dir_find(fs, dir, name, &ino, NULL);
    if (!err)
        err = iget(fs, ino, &e);
    if (!err && !S_ISDIR(e->v.mode))
        err = -ENOTDIR;
    if (!err) {
        err = dir_empty(fs, e);
        err = err < 0 ? err : err ? 0 : -ENOTEMPTY;
    }
    if (!err)
        err = dir_remove(fs, dir, name);
    if (!err) {
        e->v.nlink = 0;
        e->v.ctime = ktime_seconds();
        if (dir->v.nlink > 2)
            dir->v.nlink--;
        inode_write(fs, e);
        inode_write(fs, dir);
    }
    mutex_unlock(&fs->lock);
    vnode_put(e ? &e->v : NULL);
    return err;
}

static int ext2_link(struct vnode *dir_v, const char *name, struct vnode *target)
{
    struct ext2_fs *fs = fs_of(dir_v);
    struct enode *dir = enode_of(dir_v), *e = enode_of(target);
    int err;

    if (strlen(name) > NAME_MAX_LEN)
        return -ENAMETOOLONG;
    if (S_ISDIR(target->mode))
        return -EPERM;
    mutex_lock(&fs->lock);
    err = dir->v.nlink ? dir_find(fs, dir, name, NULL, NULL) : -ENOENT;
    err = err == -ENOENT && dir->v.nlink ? 0 : err ? err : -EEXIST;
    if (!err && e->v.nlink >= LINK_MAX)
        err = -EMLINK;
    // a file with no name left, which only an open descriptor keeps, gets none back
    if (!err && !e->v.nlink)
        err = -ENOENT;
    if (!err)
        err = dir_add(fs, dir, name, e->v.ino, e->v.mode);
    if (!err) {
        e->v.nlink++;
        e->v.ctime = ktime_seconds();
        inode_write(fs, e);
    }
    inode_write(fs, dir);
    mutex_unlock(&fs->lock);
    return err;
}

static int ext2_symlink(struct vnode *dir_v, const char *name, const char *target)
{
    struct ext2_fs *fs = fs_of(dir_v);
    struct enode *dir = enode_of(dir_v), *e = NULL;
    size_t len = strlen(target);
    int err;

    if (strlen(name) > NAME_MAX_LEN || len >= fs->block_size)
        return -ENAMETOOLONG;
    mutex_lock(&fs->lock);
    err = dir->v.nlink ? dir_find(fs, dir, name, NULL, NULL) : -ENOENT;
    err = err == -ENOENT && dir->v.nlink ? 0 : err ? err : -EEXIST;
    if (!err)
        err = enode_new(fs, dir, S_IFLNK | 0777, 0, &e);
    if (!err) {
        if (len < FAST_LINK_MAX) {
            memcpy(e->block, target, len);
        } else {
            struct buf b;
            uint32_t block;
            int fresh;

            err = bmap(fs, e, 0, 1, &block, &fresh);
            if (!err)
                err = block_get(fs, block, 0, &b);
            if (!err) {
                memset(b.data, 0, fs->block_size);
                memcpy(b.data, target, len);
                buf_dirty(&b, 0);
                buf_put(&b);
            }
        }
        e->v.size = len;
        if (!err)
            err = dir_add(fs, dir, name, e->v.ino, S_IFLNK);
        if (err)
            e->v.nlink = 0;
        else
            inode_write(fs, e);
        inode_write(fs, dir);
    }
    mutex_unlock(&fs->lock);
    vnode_put(e ? &e->v : NULL);
    return err;
}

static long ext2_readlink(struct vnode *v, char *buf, size_t n)
{
    struct ext2_fs *fs = fs_of(v);
    struct enode *e = enode_of(v);
    long got = 0;

    mutex_lock(&fs->lock);
    if (n > v->size)
        n = (size_t)v->size;
    if (!has_blocks(fs, e)) {
        memcpy(buf, e->block, n < sizeof e->block ? n : sizeof e->block);
        got = (long)(n < sizeof e->block ? n : sizeof e->block);
    } else {
        struct buf b;
        uint32_t block;
        int err = bmap(fs, e, 0, 0, &block, NULL);

        if (!err && !block)
            err = fs_error(fs, "symbolic link %u has no text", (unsigned)v->ino);
        if (!err)
            err = block_get(fs, block, BUF_READ, &b);
        if (!err) {
            if (n > fs->block_size)
                n = fs->block_size;
            memcpy(buf, b.data, n);
            buf_put(&b);
            got = (long)n;
        } else {
            got = err;
        }
    }
    mutex_unlock(&fs->lock);
    return got;
}

static int ext2_rename(struct vnode *from_v, const char *old, struct vnode *to_v, const char *new)
{
    struct ext2_fs *fs = fs_of(from_v);
    struct enode *from = enode_of(from_v), *to = enode_of(to_v), *moved = NULL, *victim = NULL;
    uint32_t ino, target = 0;
    int err, is_dir = 0;

    if (strlen(new) > NAME_MAX_LEN)
        return -ENAMETOOLONG;
    mutex_lock(&fs->lock);
    err = dir_find(fs, from, old, &ino, NULL);
    if (!err)
        err = iget(fs, ino, &moved);
    if (!err) {
        is_dir = S_ISDIR(moved->v.mode);
        err = to->v.nlink ? dir_find(fs, to, new, &target, NULL) : -ENOENT;
        if (err == -ENOENT && to->v.nlink)
            err = 0;
    }
    // two names of one file: there is nothing to do
    if (err || target == ino)
        goto out;
    if (target) {
        err = iget(fs, target, &victim);
        if (!err && is_dir) {
            if (!S_ISDIR(victim->v.mode)) {
                err = -ENOTDIR;
            } else {
                err = dir_empty(fs, victim);
                err = err < 0 ? err : err ? 0 : -ENOTEMPTY;
            }
        } else if (!err && S_ISDIR(victim->v.mode)) {
            err = -EISDIR;
        }
    }
    if (!err && is_dir && from != to) {
        // a directory cannot be moved to somewhere inside itself
        err = is_under(fs, to, ino);
        err = err < 0 ? err : err ? -EINVAL : 0;
        if (!err && !victim && to->v.nlink >= LINK_MAX)
            err = -EMLINK;
    }
    if (err)
        goto out;

    // The file has both names for a moment, and its count of names says so first: a power cut
    // then leaves too high a count, which costs nothing, and never too low a one.
    moved->v.nlink++;
    inode_write(fs, moved);
    err = victim ? dir_set(fs, to, new, ino, moved->v.mode) : dir_add(fs, to, new, ino, moved->v.mode);
    if (err) {
        moved->v.nlink--;
    } else {
        if (victim) {
            if (is_dir) {
                victim->v.nlink = 0;
                if (to->v.nlink > 2)
                    to->v.nlink--;
            } else if (victim->v.nlink) {
                victim->v.nlink--;
            }
            victim->v.ctime = ktime_seconds();
            inode_write(fs, victim);
        }
        err = dir_remove(fs, from, old);
        // if the old name could not be taken away, the file keeps both and its count is right
        if (!err)
            moved->v.nlink--;
        if (is_dir && from != to && !err) {
            err = dir_set(fs, moved, "..", to->v.ino, S_IFDIR);
            if (from->v.nlink > 2)
                from->v.nlink--;
            to->v.nlink++;
        }
    }
    moved->v.ctime = ktime_seconds();
    inode_write(fs, moved);
    inode_write(fs, from);
    if (to != from)
        inode_write(fs, to);
out:
    mutex_unlock(&fs->lock);
    vnode_put(moved ? &moved->v : NULL);
    vnode_put(victim ? &victim->v : NULL);
    return err;
}

static int ext2_readdir(struct vnode *dir_v, uint64_t *pos, struct pimix_dirent *out, char *name)
{
    struct ext2_fs *fs = fs_of(dir_v);
    struct enode *dir = enode_of(dir_v);
    int got = 0;

    mutex_lock(&fs->lock);
    while (!got && *pos < dir->v.size) {
        struct buf b;
        struct ext2_dirent *d;
        uint64_t n = *pos / fs->block_size, base = n * fs->block_size;
        uint32_t offset = 0, start;

        got = dir_block_get(fs, dir, n, &b);
        if (got)
            break;
        if (!b.data) {
            *pos = base + fs->block_size;
            continue;
        }
        // The position is where an entry began when it was given out; the entries may have
        // been joined since, so the block is gone through from its start to the first entry
        // at or after it.
        for (;;) {
            start = offset;
            got = next_entry(fs, dir, &b, &offset, &d);
            if (got || !d)
                break;
            if (base + start >= *pos && d->inode) {
                memcpy(name, d->name, d->name_len);
                name[d->name_len] = 0;
                out->ino = d->inode;
                out->type = fs->has_filetype ? dirent_type(d->file_type) : 0;
                got = 1;
                break;
            }
        }
        *pos = base + offset;
        buf_put(&b);
    }
    mutex_unlock(&fs->lock);
    return got;
}

static long ext2_read(struct vnode *v, void *buf, size_t n, uint64_t offset)
{
    struct ext2_fs *fs = fs_of(v);
    struct enode *e = enode_of(v);
    size_t done = 0;
    int err = 0;

    mutex_lock(&fs->lock);
    if (offset >= v->size)
        n = 0;
    else if (n > v->size - offset)
        n = (size_t)(v->size - offset);
    while (done < n) {
        uint32_t within = (uint32_t)(offset % fs->block_size), block;
        size_t part = fs->block_size - within < n - done ? fs->block_size - within : n - done;
        struct buf b;

        err = bmap(fs, e, offset / fs->block_size, 0, &block, NULL);
        if (err)
            break;
        if (block) {
            err = block_get(fs, block, BUF_READ, &b);
            if (err)
                break;
            memcpy((char *)buf + done, b.data + within, part);
            buf_put(&b);
        } else {
            memset((char *)buf + done, 0, part);
        }
        done += part;
        offset += part;
    }
    mutex_unlock(&fs->lock);
    return done ? (long)done : err;
}

static long ext2_write(struct vnode *v, const void *buf, size_t n, uint64_t offset)
{
    struct ext2_fs *fs = fs_of(v);
    struct enode *e = enode_of(v);
    size_t done = 0;
    int err = 0;

    if (!S_ISREG(v->mode))
        return -EINVAL;
    if (offset >= fs->max_size)
        return n ? -EFBIG : 0;
    if (n > fs->max_size - offset)
        n = (size_t)(fs->max_size - offset);
    mutex_lock(&fs->lock);
    while (done < n) {
        uint32_t within = (uint32_t)(offset % fs->block_size), block;
        size_t part = fs->block_size - within < n - done ? fs->block_size - within : n - done;
        struct buf b;
        int fresh = 0;

        err = bmap(fs, e, offset / fs->block_size, 1, &block, &fresh);
        if (err)
            break;
        // a block that is to be filled, or that is new, need not be read first
        err = block_get(fs, block, fresh || part == fs->block_size ? 0 : BUF_READ, &b);
        if (err)
            break;
        if (fresh && part != fs->block_size)
            memset(b.data, 0, fs->block_size);
        memcpy(b.data + within, (const char *)buf + done, part);
        buf_dirty(&b, 0);
        buf_put(&b);
        done += part;
        offset += part;
        if (offset > v->size)
            v->size = offset;
    }
    // even a write that failed may have taken blocks, which the inode must then say it has
    v->mtime = v->ctime = ktime_seconds();
    inode_write(fs, e);
    mutex_unlock(&fs->lock);
    return done ? (long)done : err;
}

static int truncate_locked(struct ext2_fs *fs, struct enode *e, uint64_t size)
{
    uint64_t keep = (size + fs->block_size - 1) / fs->block_size;
    int err = 0;

    if (size < e->v.size) {
        uint32_t within = (uint32_t)(size % fs->block_size), block;

        // What is cut off the last block that stays must read as zeros if the file grows again.
        if (within) {
            struct buf b;

            err = bmap(fs, e, size / fs->block_size, 0, &block, NULL);
            if (!err && block) {
                err = block_get(fs, block, BUF_READ, &b);
                if (!err) {
                    memset(b.data + within, 0, fs->block_size - within);
                    buf_dirty(&b, 0);
                    buf_put(&b);
                }
            }
        }
        if (!err)
            err = shrink_to(fs, e, keep);
    }
    if (!err)
        e->v.size = size;
    e->v.mtime = e->v.ctime = ktime_seconds();
    inode_write(fs, e);
    return err;
}

static int ext2_truncate(struct vnode *v, uint64_t size)
{
    struct ext2_fs *fs = fs_of(v);
    int err;

    if (size > fs->max_size)
        return -EFBIG;
    mutex_lock(&fs->lock);
    err = truncate_locked(fs, enode_of(v), size);
    mutex_unlock(&fs->lock);
    return err;
}

static int ext2_attr_changed(struct vnode *v)
{
    struct ext2_fs *fs = fs_of(v);
    int err;

    mutex_lock(&fs->lock);
    err = inode_write(fs, enode_of(v));
    mutex_unlock(&fs->lock);
    return err;
}

// Called when nothing refers to an inode any more. One that still has a name needs nothing
// done, its copy in the cache being as good; one that has none gives back what it holds.
static void ext2_release(struct vnode *v)
{
    struct ext2_fs *fs = fs_of(v);
    struct enode *e = enode_of(v);

    if (v->nlink || (fs->mount.flags & PIMIX_MS_RDONLY)) {
        unhash(fs, e);
        kfree(e);
        return;
    }
    // Nothing can find the inode while this sleeps: no directory has it, and its number is
    // not given to anything new until the bitmap says it is free, which is done below.
    mutex_lock(&fs->lock);
    if (has_blocks(fs, e))
        shrink_to(fs, e, 0);
    e->v.size = 0;
    inode_write(fs, e);
    struct buf b;
    struct ext2_inode *raw;
    if (inode_get(fs, v->ino, &b, &raw) == 0) {
        uint32_t now = (uint32_t)ktime_seconds();

        // a time of zero says "never deleted", and checkers read one below the count of
        // inodes as a link in ext3's list of orphans: a clock that was never set gives both
        raw->dtime = now > fs->inodes_count ? now : fs->inodes_count;
        buf_dirty(&b, BUF_META);
        buf_put(&b);
    }
    inode_free(fs, v->ino, S_ISDIR(v->mode));
    unhash(fs, e);
    mutex_unlock(&fs->lock);
    kfree(e);
}

static const struct vnode_ops ext2_ops = {
    .lookup = ext2_lookup,
    .create = ext2_create,
    .mkdir = ext2_mkdir,
    .unlink = ext2_unlink,
    .rmdir = ext2_rmdir,
    .rename = ext2_rename,
    .link = ext2_link,
    .symlink = ext2_symlink,
    .readdir = ext2_readdir,
    .read = ext2_read,
    .write = ext2_write,
    .truncate = ext2_truncate,
    .readlink = ext2_readlink,
    .attr_changed = ext2_attr_changed,
    .release = ext2_release,
};

// The file system as a whole.

// Puts the counts of what is free, and whether the file system is in a state to be mounted
// without a check, into the superblock.
static void super_write(struct ext2_fs *fs, int clean)
{
    struct buf b;
    struct ext2_super *sb;

    // a file with no name that is still open has blocks that only a check gives back
    for (unsigned i = 0; i < HASH_SIZE && clean; i++) {
        for (const struct enode *e = fs->hash[i]; e && clean; e = e->hash_next) {
            if (!e->v.nlink)
                clean = 0;
        }
    }
    // It is not clean if anything was lost, which is known only when all has been written.
    if (clean) {
        bcache_sync(fs->dev);
        clean = fs->dev->lost_writes == fs->lost_before;
    }
    if (buf_get(fs->dev, SUPER_SECTOR, 2, BUF_READ, &b))
        return;
    sb = (struct ext2_super *)b.data;
    sb->free_blocks_count = fs->free_blocks;
    sb->free_inodes_count = fs->free_inodes;
    sb->wtime = (uint32_t)ktime_seconds();
    if (clean && fs->was_clean && !fs->errors)
        sb->state |= STATE_VALID;
    else
        sb->state &= (uint16_t)~STATE_VALID;
    if (fs->errors)
        sb->state |= STATE_ERROR;
    buf_dirty(&b, BUF_META);
    buf_put(&b);
}

// Marks the file system as in use, which is how it is found after a power cut.
static void begin_writing(struct ext2_fs *fs)
{
    struct buf b;
    struct ext2_super *sb;

    fs->lost_before = fs->dev->lost_writes;
    if (buf_get(fs->dev, SUPER_SECTOR, 2, BUF_READ, &b))
        return;
    sb = (struct ext2_super *)b.data;
    fs->was_clean = (sb->state & STATE_VALID) && !(sb->state & STATE_ERROR);
    if (!fs->was_clean)
        kprintf("%s: was not unmounted cleanly; check it with fsck.ext2\n", fs->dev->name);
    sb->state &= (uint16_t)~STATE_VALID;
    sb->mnt_count++;
    sb->mtime = (uint32_t)ktime_seconds();
    buf_dirty(&b, BUF_META);
    buf_put(&b);
    // on the card before anything else is changed, or a power cut could leave changes half
    // made in a file system that still says it is clean
    bcache_sync(fs->dev);
}

static int ext2_sync(struct mount *m)
{
    struct ext2_fs *fs = (struct ext2_fs *)m;

    mutex_lock(&fs->lock);
    super_write(fs, 0);
    mutex_unlock(&fs->lock);
    return 0;
}

static int ext2_remount(struct mount *m, uint32_t flags)
{
    struct ext2_fs *fs = (struct ext2_fs *)m;
    int err = 0;

    mutex_lock(&fs->lock);
    if (flags & PIMIX_MS_RDONLY)
        super_write(fs, 1);
    else if (fs->errors || fs->read_only_features)
        err = -EROFS;
    else
        begin_writing(fs);
    mutex_unlock(&fs->lock);
    return err;
}

static void ext2_unmount(struct mount *m)
{
    struct ext2_fs *fs = (struct ext2_fs *)m;

    if (!(m->flags & PIMIX_MS_RDONLY)) {
        mutex_lock(&fs->lock);
        super_write(fs, 1);
        mutex_unlock(&fs->lock);
    }
    for (unsigned i = 0; i < HASH_SIZE; i++) {
        while (fs->hash[i]) {
            struct enode *e = fs->hash[i];

            fs->hash[i] = e->hash_next;
            kfree(e);
        }
    }
    kfree(fs);
}

static int ext2_statfs(struct mount *m, struct pimix_statfs *st)
{
    struct ext2_fs *fs = (struct ext2_fs *)m;

    st->bsize = fs->block_size;
    st->blocks = fs->blocks_count - fs->overhead;
    st->bfree = fs->free_blocks;
    st->bavail = fs->free_blocks > fs->r_blocks ? fs->free_blocks - fs->r_blocks : 0;
    st->files = fs->inodes_count;
    st->ffree = fs->free_inodes;
    st->namemax = NAME_MAX_LEN;
    return 0;
}

static const struct mount_ops ext2_mount_ops = {
    .sync = ext2_sync,
    .unmount = ext2_unmount,
    .statfs = ext2_statfs,
    .remount = ext2_remount,
};

// Whether a group begins with a copy of the superblock and the group descriptors: all do
// unless the file system keeps them only in groups 0, 1 and the powers of 3, 5 and 7.
static int has_super(uint32_t group, int sparse)
{
    if (!sparse || group <= 1)
        return 1;
    for (uint32_t base = 3; base <= 7; base += 2) {
        uint32_t n = base;

        while (n < group)
            n *= base;
        if (n == group)
            return 1;
    }
    return 0;
}

// The file system's journal, for journal.c.
struct log {
    struct ext2_fs *fs;
    struct enode inode;
};

static int log_block(struct log *l, uint32_t n, int flags, struct buf *b)
{
    uint32_t block;
    int err = bmap(l->fs, &l->inode, n, 0, &block, NULL);

    if (!err && !block)
        err = -EINVAL;
    return err ? err : block_get(l->fs, block, flags, b);
}

static int log_read(void *arg, uint32_t n, void *to)
{
    struct log *l = arg;
    struct buf b;
    int err = log_block(l, n, BUF_READ, &b);

    if (err)
        return err;
    memcpy(to, b.data, l->fs->block_size);
    buf_put(&b);
    return 0;
}

static void replace(struct ext2_fs *fs, struct buf *b, const void *from)
{
    memcpy(b->data, from, fs->block_size);
    // not as BUF_META, since what was found out about the block's checksum no longer holds
    buf_dirty(b, 0);
    buf_put(b);
}

static int log_write(void *arg, uint32_t n, const void *from)
{
    struct log *l = arg;
    struct buf b;
    int err = log_block(l, n, 0, &b);

    if (!err)
        replace(l->fs, &b, from);
    return err;
}

static int log_write_back(void *arg, uint32_t block, const void *from)
{
    struct ext2_fs *fs = ((struct log *)arg)->fs;
    struct buf b;
    // block 0 is before the first of a file system only where that has blocks of 1 KB
    int err = buf_get(fs->dev, block * fs->sectors_per_block, fs->sectors_per_block, 0, &b);

    if (!err)
        replace(fs, &b, from);
    return err;
}

static int log_flush(void *arg)
{
    struct ext2_fs *fs = ((struct log *)arg)->fs;
    int err = bcache_sync(fs->dev);

    // the task that writes in the background may have been the one to lose something
    return err ? err : fs->dev->lost_writes == fs->lost_before ? 0 : -EIO;
}

// Writes back what the journal holds, and then takes away the mark that says it holds something.
static int recover(struct ext2_fs *fs, uint32_t inum)
{
    // an inode in memory is too large for a kernel stack
    struct log *l = kzalloc(sizeof *l);
    struct journal_io io = { .fs = l, .block_size = fs->block_size, .blocks_count = fs->blocks_count,
                             .read_log = log_read, .write_log = log_write, .write = log_write_back,
                             .flush = log_flush, .alloc = kmalloc, .release = kfree };
    struct journal_result result;
    struct ext2_super *sb;
    struct buf b;
    int err;

    if (!l)
        return -ENOMEM;
    l->fs = fs;
    fs->lost_before = fs->dev->lost_writes;
    // so that an error does not have the superblock written, whose counts are not known yet
    fs->mount.flags |= PIMIX_MS_RDONLY;
    // no other inode is ever given to a journal inside the file system
    err = inum == JOURNAL_INO ? enode_load(fs, inum, &l->inode) : -EINVAL;
    if (!err && (!S_ISREG(l->inode.v.mode) || !l->inode.v.nlink))
        err = -EINVAL;
    if (!err)
        err = journal_replay(&io, &result);
    kfree(l);
    if (err) {
        kprintf("%s: the journal could not be written back: %s\n", fs->dev->name,
                err == -ENOTSUP  ? "it has features that are not supported"
                : err == -EINVAL ? "it is damaged"
                                 : "the device failed, or there is not enough memory");
        return err;
    }
    err = buf_get(fs->dev, SUPER_SECTOR, 2, BUF_READ, &b);
    if (err)
        return err;
    sb = (struct ext2_super *)b.data;
    if (fs->meta_csum && crc32c(~0u, sb, offsetof(struct ext2_super, checksum)) != sb->checksum)
        result.damaged = 1;
    sb->feature_incompat &= ~(uint32_t)INCOMPAT_RECOVER;
    if (result.damaged)
        sb->state |= STATE_ERROR;
    if (fs->meta_csum)
        sb->checksum = crc32c(~0u, sb, offsetof(struct ext2_super, checksum));
    buf_dirty(&b, BUF_META);
    buf_put(&b);
    kprintf("%s: was not unmounted; %u blocks were written back from its journal%s\n", fs->dev->name,
            (unsigned)result.blocks, result.damaged ? ", part of which is damaged: check it" : "");
    fs->lost_before = fs->dev->lost_writes;
    return bcache_sync(fs->dev);
}

static int refuse(struct blockdev *dev, const char *kind, const char *why)
{
    kprintf("%s: %s, but %s\n", dev->name, kind, why);
    return -ENOTSUP;
}

// The name, as mke2fs has it, of a feature without which the file system cannot be read here.
static const char *unknown_feature(const struct ext2_super *s)
{
    static const struct {
        uint32_t bit;
        const char *name;
    } names[] = {
        { 0x00001, "compression" }, { 0x00008, "journal_dev" }, { 0x00010, "meta_bg" },     { 0x00100, "mmp" },
        { 0x00400, "ea_inode" },    { 0x01000, "dirdata" },     { 0x04000, "large_dir" },   { 0x08000, "inline_data" },
        { 0x10000, "encrypt" },     { 0x20000, "casefold" },
    };
    uint32_t unknown = s->feature_incompat & ~(uint32_t)INCOMPAT_KNOWN;

    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (unknown & names[i].bit)
            return names[i].name;
    }
    if (unknown)
        return "one that is newer than this";
    return (s->feature_ro_compat & RO_COMPAT_BIGALLOC) ? "bigalloc" : NULL;
}

// `s` is a copy of the superblock. If the journal had to be written back, -EAGAIN is returned, and
// the superblock is to be read again.
static int mount_super(struct blockdev *dev, uint32_t flags, struct ext2_super *s, int want_ext4, struct mount **out)
{
    struct ext2_fs *fs;
    struct enode *root;
    struct buf b;
    const char *kind, *feature;
    uint32_t table_blocks, descriptor_blocks;
    int is_ext4, err = 0;

    if (s->magic != MAGIC)
        return -EINVAL;
    if (s->rev_level == 0) {
        s->inode_size = GOOD_OLD_INODE;
        s->first_ino = GOOD_OLD_FIRST;
        // which began with revision 1
        if (s->feature_compat || s->feature_incompat || s->feature_ro_compat)
            return refuse(dev, "ext2", "with a superblock that cannot be right");
    }
    is_ext4 = (s->feature_incompat & ~(uint32_t)INCOMPAT_EXT2) || (s->feature_ro_compat & ~(uint32_t)RO_COMPAT_EXT2);
    if (want_ext4 && !is_ext4)
        return -EINVAL;
    kind = is_ext4 ? "ext4" : "ext2";
    if (is_ext4 && !want_ext4)
        return refuse(dev, kind, "asked for as ext2");
    if (s->log_block_size > 2)
        return refuse(dev, kind, "with blocks of more than 4 KB");
    feature = unknown_feature(s);
    if (feature) {
        kprintf("%s: %s, but with a feature that is not supported: %s\n", dev->name, kind, feature);
        return -ENOTSUP;
    }
    // The superblock is in two sectors, and the loss of power may have come between them; the
    // journal then has all of it, and what finds the journal is never changed.
    if ((s->feature_ro_compat & RO_COMPAT_META_CSUM) && !(s->feature_incompat & INCOMPAT_RECOVER) &&
        (s->checksum_type != CHECKSUM_CRC32C || crc32c(~0u, s, offsetof(struct ext2_super, checksum)) != s->checksum))
        return refuse(dev, kind, "with a superblock whose checksum is wrong");
    if ((s->feature_incompat & INCOMPAT_RECOVER) && dev->readonly)
        return refuse(dev, kind, "with a journal to be written back, on a device that cannot be written");
    if (is_ext4 && !(flags & PIMIX_MS_RDONLY)) {
        kprintf("%s: ext4, which can be mounted read-only and no more\n", dev->name);
        return -EROFS;
    }

    uint32_t block_size = 1024u << s->log_block_size;
    if (s->inode_size < GOOD_OLD_INODE || s->inode_size > block_size || (s->inode_size & (s->inode_size - 1)) ||
        !s->blocks_per_group || s->blocks_per_group > 8 * block_size || !s->inodes_per_group ||
        s->inodes_per_group > 8 * block_size || s->first_data_block != (block_size == 1024 ? 1u : 0u) ||
        s->blocks_count_high || s->blocks_count <= s->first_data_block ||
        s->blocks_count > dev->sectors / (block_size / SECTOR_SIZE))
        return refuse(dev, kind, "with a superblock that cannot be right");
    if (!(s->feature_incompat & INCOMPAT_64BIT))
        s->desc_size = sizeof(struct ext2_group);
    else if (s->desc_size < 64 || s->desc_size > block_size || (s->desc_size & (s->desc_size - 1)))
        return refuse(dev, kind, "with a superblock that cannot be right");

    fs = kzalloc(sizeof *fs);
    if (!fs)
        return -ENOMEM;
    fs->mount.ops = &ext2_mount_ops;
    fs->mount.flags = flags & PIMIX_MS_RDONLY;
    list_init(&fs->mount.link);
    fs->lock = (struct mutex)MUTEX_INIT(fs->lock);
    fs->dev = dev;
    fs->block_size = block_size;
    fs->sectors_per_block = block_size / SECTOR_SIZE;
    fs->addr_per_block = block_size / 4;
    fs->blocks_count = s->blocks_count;
    fs->r_blocks = s->r_blocks_count;
    fs->first_data_block = s->first_data_block;
    fs->blocks_per_group = s->blocks_per_group;
    fs->inodes_per_group = s->inodes_per_group;
    fs->group_count = (s->blocks_count - s->first_data_block + s->blocks_per_group - 1) / s->blocks_per_group;
    fs->inodes_count = s->inodes_count;
    fs->inode_size = s->inode_size;
    fs->first_ino = s->first_ino;
    fs->has_filetype = (s->feature_incompat & INCOMPAT_FILETYPE) != 0;
    fs->read_only_features = (uint8_t)is_ext4;
    fs->has_extents = (s->feature_incompat & INCOMPAT_EXTENTS) != 0;
    fs->desc_size = s->desc_size;
    fs->meta_csum = (s->feature_ro_compat & RO_COMPAT_META_CSUM) != 0;
    fs->gdt_csum = (s->feature_ro_compat & RO_COMPAT_GDT_CSUM) != 0;
    memcpy(fs->uuid, s->uuid, sizeof fs->uuid);
    fs->seed = (s->feature_incompat & INCOMPAT_CSUM_SEED) ? s->checksum_seed : crc32c(~0u, s->uuid, sizeof s->uuid);
    // the count of a file's blocks, kept in units of 512 bytes, has 32 bits, and without the
    // feature for large files so has its size, less the sign
    fs->max_size = (s->feature_ro_compat & RO_COMPAT_LARGE_FILE) ? 0xffffffffull * 256 : 0x7fffffffull;
    if (s->inodes_count > fs->group_count * s->inodes_per_group) {
        kfree(fs);
        return refuse(dev, kind, "with a superblock that cannot be right");
    }

    if (s->feature_incompat & INCOMPAT_RECOVER) {
        err = recover(fs, s->journal_inum);
        kfree(fs);
        return err ? err : -EAGAIN;
    }

    // the counts in the groups are kept up as blocks are taken and freed, and the ones in
    // the superblock only when it is written, so the first are the ones to believe
    table_blocks = (s->inodes_per_group * s->inode_size + block_size - 1) / block_size;
    descriptor_blocks = (fs->group_count * fs->desc_size + block_size - 1) / block_size;
    fs->overhead = s->first_data_block;
    for (uint32_t group = 0; group < fs->group_count && !err; group++) {
        struct ext2_group *g;

        err = group_get(fs, group, &b, &g);
        if (err)
            break;
        fs->free_blocks += g->free_blocks_count;
        fs->free_inodes += g->free_inodes_count;
        buf_put(&b);
        fs->overhead += 2 + table_blocks;
        if (has_super(group, s->feature_ro_compat & RO_COMPAT_SPARSE))
            fs->overhead += 1 + descriptor_blocks;
    }
    // ext4 has a count of all that is not for files, the journal included
    if (is_ext4 && s->overhead_blocks && s->overhead_blocks < fs->blocks_count - fs->free_blocks)
        fs->overhead = s->overhead_blocks;
    if (!err)
        err = iget(fs, ROOT_INO, &root);
    if (!err && !S_ISDIR(root->v.mode)) {
        // not through vnode_put(), which would have the inode freed as one with no name
        fs->mount.flags |= PIMIX_MS_RDONLY;
        vnode_put(&root->v);
        err = refuse(dev, kind, "with a root that is not a directory");
    }
    if (err) {
        kfree(fs);
        return err;
    }
    fs->mount.root = &root->v;
    if (!(flags & PIMIX_MS_RDONLY))
        begin_writing(fs);
    *out = &fs->mount;
    return 0;
}

static int mount_kind(struct blockdev *dev, uint32_t flags, int want_ext4, struct mount **out)
{
    // too large for a kernel stack
    struct ext2_super *s;
    struct buf b;
    int err = 0;

    if (dev->sectors < 2 * SUPER_SECTOR)
        return -EINVAL;
    s = kmalloc(sizeof *s);
    if (!s)
        return -ENOMEM;
    // a second time if the journal was written back, and never a third
    for (int tries = 0; tries < 2; tries++) {
        err = buf_get(dev, SUPER_SECTOR, 2, BUF_READ, &b);
        if (err)
            break;
        memcpy(s, b.data, sizeof *s);
        buf_put(&b);
        err = mount_super(dev, flags, s, want_ext4, out);
        if (err != -EAGAIN)
            break;
    }
    kfree(s);
    return err == -EAGAIN ? -EIO : err;
}

static int ext2_mount(struct blockdev *dev, uint32_t flags, const char *options, struct mount **out)
{
    (void)options;
    return mount_kind(dev, flags, 0, out);
}

static int ext4_mount(struct blockdev *dev, uint32_t flags, const char *options, struct mount **out)
{
    (void)options;
    return mount_kind(dev, flags, 1, out);
}

const struct fs_type ext2_type = { .name = "ext2", .needs_device = 1, .mount = ext2_mount };
const struct fs_type ext4_type = { .name = "ext4", .needs_device = 1, .mount = ext4_mount };
