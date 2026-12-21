#include "fs/fat.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "block/bcache.h"
#include "block/block.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/ktime.h"
#include "core/sched.h"

// A file is known by the place of its entry in its directory, and has one node in memory for
// as long as anything refers to it. Every node keeps a reference to the node of the directory
// it is in, so the way up from anything in use is in memory and a directory knows where its
// own entry is.
//
// Each operation holds the volume's lock from start to end, and before it lets the lock go
// has put what it changed of a file's entry into the block cache: a node is the same as its
// entry in the cache whenever the lock is free. The table of clusters is never copied into
// memory of the driver's own; it is read and changed through the cache, a sector at a time.
//
// What is on the device is little-endian and not aligned, so it is read and written a byte
// at a time.

#define ATTR_RDONLY    0x01
#define ATTR_LABEL     0x08
#define ATTR_DIR       0x10
#define ATTR_ARCHIVE   0x20
// what the slots that hold a long name have, which no file's own slot can have
#define ATTR_LONG      0x0f
#define ATTR_LONG_MASK 0x3f

#define SLOT_SIZE        32u
#define SLOTS_PER_SECTOR (SECTOR_SIZE / SLOT_SIZE)
#define DIR_SLOTS_MAX    65536u
#define LONG_UNITS       13u
#define LONG_PARTS_MAX   20u
#define NAME_UNITS_MAX   255u
#define SLOT_FREE        0xe5
#define SLOT_LAST_LONG   0x40
// in the byte of a slot that Windows NT gave a use: the name, or what follows its dot, is
// to be shown in small letters
#define CASE_BASE 0x08
#define CASE_EXT  0x10

// what fat_get() gives for every value that ends a chain
#define END_OF_CHAIN 0x0fffffffu
#define UNKNOWN      0xffffffffu
#define FILE_MAX     0xffffffffull
#define HASH_SIZE    32u
#define ALIAS_MAX    999999u

enum { IO_READ, IO_WRITE, IO_ZERO };

struct fat_node {
    struct vnode v;
    struct fat_node *hash_next;
    // the directory it is in, NULL for the root
    struct fat_node *parent;
    // where its entry is: 0 for the root, and for a file that has been removed
    uint32_t entry_sector;
    uint8_t entry_index;
    uint8_t attr;
    // the first cluster of its contents, 0 if it has none
    uint32_t first;
    // the cluster that was looked for last and its place in the chain, where the next search
    // starts if it is for that place or a later one
    uint32_t at_index;
    uint32_t at_cluster;
};

struct fat_fs {
    struct mount mount;
    struct mutex lock;
    struct blockdev *dev;
    struct fat_node *root;
    uint8_t fat32;
    uint8_t fat_copies;
    // found marked as put away in good order, which is what it is marked as again when it is
    uint8_t was_clean;
    uint8_t errors;
    uint32_t sectors_per_cluster;
    uint32_t cluster_bytes;
    uint32_t fat_start;
    uint32_t fat_sectors;
    // the root directory of FAT16, which is not made of clusters
    uint32_t root_start;
    uint32_t root_sectors;
    uint32_t data_start;
    uint32_t clusters;
    // The count the volume came with, kept up as clusters are taken and freed, or UNKNOWN if
    // it came with none. It is believed only once free_counted says that the whole table was
    // read to check it, which is put off until something asks how much room there is.
    uint32_t free_clusters;
    uint8_t free_counted;
    uint32_t next_free;
    // FAT32's sector for the two numbers above, 0 if there is none to be trusted
    uint32_t info_sector;
    struct fat_node *hash[HASH_SIZE];

    // Room for the names the one operation that holds the lock is at work on, which are too
    // long for the kernel's stack: the long name of the entry last read, the name looked for
    // or being given, and the short name that goes with a new one.
    uint16_t lfn[LONG_PARTS_MAX * LONG_UNITS + 1];
    uint16_t want[NAME_UNITS_MAX + 1];
    uint16_t want_len;
    uint8_t short_name[11];
    uint8_t base[8];
    uint8_t ext[3];
    uint8_t base_len;
    uint8_t needs_long;
    uint8_t nt_case;
    uint8_t alias_used[32];
};

// A place in a directory, with the sector it is in held while entries of that sector are
// looked at.
struct dir_cursor {
    uint32_t slot;
    uint32_t cluster;
    uint32_t sector;
    struct buf buf;
    uint8_t held;
    // past the directory's last slot
    uint8_t end;
};

// One entry of a directory: its own slot, and before that the slots of its long name.
struct dir_item {
    uint32_t first_slot;
    uint32_t slot;
    uint32_t sector;
    // how much of fs->lfn is its long name, 0 if it has only a short one
    uint16_t long_len;
    uint8_t raw[SLOT_SIZE];
};

// What a search for room for a new entry has found so far.
struct dir_room {
    uint32_t need;
    // the free slots just before the cursor, and where they began
    uint32_t run;
    uint32_t start;
    // the first of `need` free slots in a row, or UNKNOWN
    uint32_t found;
    // the slot that marks the end of the entries, or UNKNOWN if the directory has none
    uint32_t end_mark;
};

static const struct vnode_ops fat_ops;

// Code page 437's upper half, for short names written by a system that had no long ones.
static const uint16_t cp437[128] = {
    0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7, 0x00ea, 0x00eb, 0x00e8, 0x00ef, 0x00ee,
    0x00ec, 0x00c4, 0x00c5, 0x00c9, 0x00e6, 0x00c6, 0x00f4, 0x00f6, 0x00f2, 0x00fb, 0x00f9, 0x00ff, 0x00d6,
    0x00dc, 0x00a2, 0x00a3, 0x00a5, 0x20a7, 0x0192, 0x00e1, 0x00ed, 0x00f3, 0x00fa, 0x00f1, 0x00d1, 0x00aa,
    0x00ba, 0x00bf, 0x2310, 0x00ac, 0x00bd, 0x00bc, 0x00a1, 0x00ab, 0x00bb, 0x2591, 0x2592, 0x2593, 0x2502,
    0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510, 0x2514,
    0x2534, 0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f, 0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550,
    0x256c, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b, 0x256a, 0x2518, 0x250c,
    0x2588, 0x2584, 0x258c, 0x2590, 0x2580, 0x03b1, 0x00df, 0x0393, 0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4,
    0x03a6, 0x0398, 0x03a9, 0x03b4, 0x221e, 0x03c6, 0x03b5, 0x2229, 0x2261, 0x00b1, 0x2265, 0x2264, 0x2320,
    0x2321, 0x00f7, 0x2248, 0x00b0, 0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2, 0x25a0, 0x00a0,
};

static struct fat_fs *fs_of(struct vnode *v)
{
    return (struct fat_fs *)v->mount;
}

static struct fat_node *node_of(struct vnode *v)
{
    return (struct fat_node *)v;
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

// For something on the device that cannot be right: says so once, and lets nothing more be
// written, so that what is wrong is not built upon before a check has put it right.
static int fs_error(struct fat_fs *fs, const char *what)
{
    if (!fs->errors) {
        kprintf("%s: %s; the file system is now read-only and needs fsck.fat\n", fs->dev->name, what);
        fs->errors = 1;
        fs->mount.flags |= PIMIX_MS_RDONLY;
    }
    return -EIO;
}

// Times. FAT keeps the time of day of wherever the file was written and does not say where
// that was; it is taken here to be UTC.

static int64_t time_from_fat(unsigned date, unsigned time)
{
    int year = 1980 + (int)(date >> 9), month = (int)(date >> 5 & 15), day = (int)(date & 31);

    if (month < 1 || month > 12)
        month = 1;
    if (day < 1)
        day = 1;
    // the count of days is easiest for a year that begins in March
    year -= month <= 2;
    int of_era = year % 400, in_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t days = (int64_t)(year / 400) * 146097 + of_era * 365 + of_era / 4 - of_era / 100 + in_year - 719468;

    return days * 86400 + (time >> 11) * 3600 + (time >> 5 & 63) * 60 + (time & 31) * 2;
}

static void time_to_fat(int64_t t, unsigned *date, unsigned *time)
{
    // the years a date has room for: 1980 to 2107
    if (t < 315532800)
        t = 315532800;
    if (t > 4354819199ll)
        t = 4354819199ll;

    uint32_t days = (uint32_t)(t / 86400) + 719468, seconds = (uint32_t)(t % 86400);
    uint32_t era = days / 146097, of_era = days % 146097;
    uint32_t year_of_era = (of_era - of_era / 1460 + of_era / 36524 - of_era / 146096) / 365;
    uint32_t in_year = of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    uint32_t march_month = (5 * in_year + 2) / 153, day = in_year - (153 * march_month + 2) / 5 + 1;
    uint32_t month = march_month < 10 ? march_month + 3 : march_month - 9;
    uint32_t year = year_of_era + era * 400 + (month <= 2);

    *date = (year - 1980) << 9 | month << 5 | day;
    *time = seconds / 3600 << 11 | seconds / 60 % 60 << 5 | seconds % 60 / 2;
}

// The table of clusters.

static int valid(const struct fat_fs *fs, uint32_t cluster)
{
    return cluster >= 2 && cluster < fs->clusters + 2;
}

static uint32_t cluster_sector(const struct fat_fs *fs, uint32_t cluster)
{
    return fs->data_start + (cluster - 2) * fs->sectors_per_cluster;
}

// Holds the sector of one copy of the table that a cluster's entry is in, and gives the
// entry's place there.
static int fat_slot(struct fat_fs *fs, uint32_t cluster, unsigned copy, struct buf *b, uint8_t **p)
{
    uint32_t byte = cluster * (fs->fat32 ? 4 : 2);
    int err = buf_get(fs->dev, fs->fat_start + copy * fs->fat_sectors + byte / SECTOR_SIZE, 1, BUF_READ, b);

    if (!err)
        *p = b->data + byte % SECTOR_SIZE;
    return err;
}

static uint32_t fat_value(const struct fat_fs *fs, const uint8_t *p)
{
    uint32_t value = fs->fat32 ? get32(p) & 0x0fffffff : get16(p);

    return value >= (fs->fat32 ? 0x0ffffff8u : 0xfff8u) ? END_OF_CHAIN : value;
}

// What the table has for a cluster: the cluster that follows it, END_OF_CHAIN, or 0 if it
// is free.
static int fat_get(struct fat_fs *fs, uint32_t cluster, uint32_t *value)
{
    struct buf b;
    uint8_t *p;
    int err = fat_slot(fs, cluster, 0, &b, &p);

    if (err)
        return err;
    *value = fat_value(fs, p);
    buf_put(&b);
    return 0;
}

static int fat_set(struct fat_fs *fs, uint32_t cluster, uint32_t value)
{
    for (unsigned copy = 0; copy < fs->fat_copies; copy++) {
        struct buf b;
        uint8_t *p;
        int err = fat_slot(fs, cluster, copy, &b, &p);

        if (err)
            return err;
        // the top four bits of an entry of FAT32 are not part of the number and are kept
        if (fs->fat32)
            put32(p, (get32(p) & 0xf0000000) | (value & 0x0fffffff));
        else
            put16(p, value);
        buf_dirty(&b, BUF_META);
        buf_put(&b);
    }
    return 0;
}

// The cluster after one in its chain, or 0 at the chain's end.
static int chain_next(struct fat_fs *fs, uint32_t cluster, uint32_t *next)
{
    int err = fat_get(fs, cluster, next);

    if (err)
        return err;
    if (*next == END_OF_CHAIN)
        *next = 0;
    else if (!valid(fs, *next))
        return fs_error(fs, "a chain of clusters leads to one that cannot be part of it");
    return 0;
}

static int count_free(struct fat_fs *fs)
{
    uint32_t size = fs->fat32 ? 4 : 2, per = SECTOR_SIZE / size, last = fs->clusters + 1, free = 0;

    for (uint32_t c = 2; c <= last;) {
        struct buf b;
        int err = buf_get(fs->dev, fs->fat_start + c / per, 1, BUF_READ, &b);

        if (err)
            return err;
        do {
            if (!fat_value(fs, b.data + c % per * size))
                free++;
        } while (++c % per && c <= last);
        buf_put(&b);
    }
    fs->free_clusters = free;
    fs->free_counted = 1;
    return 0;
}

// Takes a free cluster, looked for from `near` onwards and then from the start, and marks it
// as the end of a chain. A file's next cluster is asked for after its last, so that a file
// written in one go lies in one piece.
static int cluster_alloc(struct fat_fs *fs, uint32_t near, uint32_t *out)
{
    uint32_t size = fs->fat32 ? 4 : 2, per = SECTOR_SIZE / size, last = fs->clusters + 1;
    uint32_t c = valid(fs, near) ? near : fs->next_free, left = fs->clusters;

    if (fs->free_counted && !fs->free_clusters)
        return -ENOSPC;
    while (left) {
        struct buf b;
        uint32_t found = 0;
        int err = buf_get(fs->dev, fs->fat_start + c / per, 1, BUF_READ, &b);

        if (err)
            return err;
        do {
            if (!fat_value(fs, b.data + c % per * size))
                found = c;
            left--;
        } while (!found && left && ++c % per && c <= last);
        buf_put(&b);
        if (found) {
            err = fat_set(fs, found, END_OF_CHAIN);
            if (err)
                return err;
            // a count of none that the volume came with has just been shown to be wrong
            if (fs->free_clusters != UNKNOWN)
                fs->free_clusters = fs->free_clusters ? fs->free_clusters - 1 : UNKNOWN;
            fs->next_free = found < last ? found + 1 : 2;
            *out = found;
            return 0;
        }
        if (c > last)
            c = 2;
    }
    fs->free_clusters = 0;
    fs->free_counted = 1;
    return -ENOSPC;
}

static int chain_free(struct fat_fs *fs, uint32_t cluster)
{
    for (uint32_t done = 0; cluster; done++) {
        uint32_t next;
        int err;

        // more steps than there are clusters would be a chain that leads back into itself
        if (!valid(fs, cluster) || done > fs->clusters)
            return fs_error(fs, "a chain of clusters has no end");
        err = chain_next(fs, cluster, &next);
        if (!err)
            err = fat_set(fs, cluster, 0);
        if (err)
            return err;
        if (fs->free_clusters != UNKNOWN)
            fs->free_clusters++;
        cluster = next;
    }
    return 0;
}

// Finds the cluster that is number `index` in a file's or directory's chain, 0 if the chain is
// shorter than that.
static int cluster_at(struct fat_fs *fs, struct fat_node *n, uint32_t index, uint32_t *out)
{
    uint32_t i = 0, c = n->first;

    if (n->at_cluster && n->at_index <= index) {
        i = n->at_index;
        c = n->at_cluster;
    }
    if (c && !valid(fs, c))
        return fs_error(fs, "an entry gives a first cluster that the volume does not have");
    while (c && i < index) {
        int err = chain_next(fs, c, &c);

        if (err)
            return err;
        i++;
    }
    if (c) {
        n->at_index = index;
        n->at_cluster = c;
    }
    *out = c;
    return 0;
}

// As cluster_at(), but a chain that is too short is made longer. If that fails part of the
// way, what was added stays, for the caller to cut off again.
static int chain_reach(struct fat_fs *fs, struct fat_node *n, uint32_t index, uint32_t *out)
{
    uint32_t i = 0, c = n->first, next;
    int err;

    if (n->at_cluster && n->at_index <= index) {
        i = n->at_index;
        c = n->at_cluster;
    }
    if (!c) {
        err = cluster_alloc(fs, 0, &c);
        if (err)
            return err;
        n->first = c;
    } else if (!valid(fs, c)) {
        return fs_error(fs, "an entry gives a first cluster that the volume does not have");
    }
    while (i < index) {
        err = chain_next(fs, c, &next);
        if (!err && !next) {
            err = cluster_alloc(fs, c + 1, &next);
            if (!err)
                err = fat_set(fs, c, next);
        }
        if (err)
            return err;
        c = next;
        i++;
        n->at_index = i;
        n->at_cluster = c;
    }
    n->at_index = index;
    n->at_cluster = c;
    *out = c;
    return 0;
}

// Cuts a chain down to its first `keep` clusters and frees the rest.
static int chain_trim(struct fat_fs *fs, struct fat_node *n, uint32_t keep)
{
    uint32_t last, rest = n->first;
    int err = 0;

    n->at_cluster = 0;
    if (keep) {
        err = cluster_at(fs, n, keep - 1, &last);
        if (err || !last)
            return err;
        err = chain_next(fs, last, &rest);
        if (!err && rest)
            err = fat_set(fs, last, END_OF_CHAIN);
    } else {
        n->first = 0;
    }
    return err ? err : chain_free(fs, rest);
}

// Fills a cluster with zeros, as one that is to be part of a directory must be.
static int cluster_clear(struct fat_fs *fs, uint32_t cluster)
{
    uint32_t sector = cluster_sector(fs, cluster), left = fs->sectors_per_cluster;

    while (left) {
        // the cache gives out no more at a time than lies within one of its pieces
        uint32_t count = BCACHE_PIECE_SECTORS - sector % BCACHE_PIECE_SECTORS;
        struct buf b;
        int err;

        if (count > left)
            count = left;
        err = buf_get(fs->dev, sector, count, 0, &b);
        if (err)
            return err;
        memset(b.data, 0, count * SECTOR_SIZE);
        buf_dirty(&b, BUF_META);
        buf_put(&b);
        sector += count;
        left -= count;
    }
    return 0;
}

static uint32_t clusters_for(const struct fat_fs *fs, uint64_t size)
{
    return (uint32_t)((size + fs->cluster_bytes - 1) / fs->cluster_bytes);
}

// Reads, writes or clears a part of a file that has clusters for all of it, taking at a time
// as many sectors of one cluster as the cache gives out together. *done is how far it got.
static int file_io(struct fat_fs *fs, struct fat_node *n, int what, void *data, uint64_t offset, uint64_t length,
                   uint64_t *done)
{
    uint8_t *at = data;

    while (length) {
        uint32_t within = (uint32_t)(offset % fs->cluster_bytes), in_sector = within % SECTOR_SIZE;
        uint32_t cluster, sector, count, bytes;
        struct buf b;
        int whole, err = cluster_at(fs, n, (uint32_t)(offset / fs->cluster_bytes), &cluster);

        if (err)
            return err;
        if (!cluster)
            return fs_error(fs, "a file's chain of clusters is shorter than the file");
        sector = cluster_sector(fs, cluster) + within / SECTOR_SIZE;
        count = fs->sectors_per_cluster - within / SECTOR_SIZE;
        if (count > BCACHE_PIECE_SECTORS - sector % BCACHE_PIECE_SECTORS)
            count = BCACHE_PIECE_SECTORS - sector % BCACHE_PIECE_SECTORS;
        if ((uint64_t)count * SECTOR_SIZE - in_sector > length)
            count = (uint32_t)((in_sector + length + SECTOR_SIZE - 1) / SECTOR_SIZE);
        bytes = count * SECTOR_SIZE - in_sector;
        if (bytes > length)
            bytes = (uint32_t)length;
        // sectors that are filled from end to end need not be read first
        whole = !in_sector && bytes == count * SECTOR_SIZE;
        err = buf_get(fs->dev, sector, count, what == IO_READ || !whole ? BUF_READ : 0, &b);
        if (err)
            return err;
        if (what == IO_READ) {
            memcpy(at, b.data + in_sector, bytes);
        } else {
            if (what == IO_WRITE)
                memcpy(b.data + in_sector, at, bytes);
            else
                memset(b.data + in_sector, 0, bytes);
            buf_dirty(&b, 0);
        }
        buf_put(&b);
        if (at)
            at += bytes;
        offset += bytes;
        length -= bytes;
        if (done)
            *done += bytes;
    }
    return 0;
}

// Names. On the device a long name is UTF-16; the file layer's names are UTF-8.

// Small letters are taken for their capitals when names are compared: those of ASCII and of
// Latin-1, and no others.
static uint16_t fold(uint16_t c)
{
    if ((c >= 'a' && c <= 'z') || (c >= 0xe0 && c <= 0xfe && c != 0xf7))
        return (uint16_t)(c - 32);
    return c;
}

static int same_name(const uint16_t *a, unsigned a_len, const uint16_t *b, unsigned b_len)
{
    if (a_len != b_len)
        return 0;
    for (unsigned i = 0; i < a_len; i++) {
        if (fold(a[i]) != fold(b[i]))
            return 0;
    }
    return 1;
}

// Puts a name into fs->want. With strict, a name that a new file must not be given is
// refused: one with a character that Windows does not take, or that ends in a dot or a space.
static int want_set(struct fat_fs *fs, const char *name, int strict)
{
    const uint8_t *s = (const uint8_t *)name;
    unsigned n = 0;

    while (*s) {
        uint32_t c = *s++;
        unsigned more = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 4;

        if (more == 4)
            return -EINVAL;
        if (more)
            c &= 0x3fu >> more;
        for (; more; more--) {
            if ((*s & 0xc0) != 0x80)
                return -EINVAL;
            c = c << 6 | (*s++ & 0x3f);
        }
        if (c > 0x10ffff || (c >= 0xd800 && c < 0xe000))
            return -EINVAL;
        if (strict && (c < 0x20 || (c < 0x80 && strchr("\"*/:<>?\\|", (int)c))))
            return -EINVAL;
        if (n + (c >= 0x10000 ? 2 : 1) > NAME_UNITS_MAX)
            return -ENAMETOOLONG;
        if (c >= 0x10000) {
            c -= 0x10000;
            fs->want[n++] = (uint16_t)(0xd800 | c >> 10);
            c = 0xdc00 | (c & 0x3ff);
        }
        fs->want[n++] = (uint16_t)c;
    }
    if (strict && (!n || fs->want[n - 1] == ' ' || fs->want[n - 1] == '.'))
        return -EINVAL;
    fs->want_len = (uint16_t)n;
    return 0;
}

// Gives a name to the file layer, and its length, or -1 for one the file layer has no room
// for or could not have a file opened by.
static int units_to_utf8(const uint16_t *units, unsigned n, char *out)
{
    unsigned len = 0;

    for (unsigned i = 0; i < n; i++) {
        uint32_t c = units[i];
        unsigned bytes;

        if (c >= 0xd800 && c < 0xdc00 && i + 1 < n && units[i + 1] >= 0xdc00 && units[i + 1] < 0xe000)
            c = 0x10000 + ((c - 0xd800) << 10) + (units[++i] - 0xdc00);
        else if (c >= 0xd800 && c < 0xe000)
            c = 0xfffd;
        if (c < 0x20 || c == '/')
            return -1;
        bytes = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (len + bytes > PIMIX_NAME_MAX)
            return -1;
        if (bytes == 1) {
            out[len++] = (char)c;
        } else {
            out[len++] = (char)(0xf00 >> bytes | c >> 6 * (bytes - 1));
            for (unsigned left = bytes - 1; left--;)
                out[len++] = (char)(0x80 | (c >> 6 * left & 0x3f));
        }
    }
    out[len] = 0;
    return (int)len;
}

// The short name in a slot as it is to be shown: at most eight characters, a dot, and three.
static unsigned short_units(const uint8_t *e, uint16_t out[12])
{
    unsigned n = 0;

    for (unsigned part = 0; part < 2; part++) {
        unsigned from = part ? 8 : 0, end = part ? 11 : 8;
        int small = e[12] & (part ? CASE_EXT : CASE_BASE);

        while (end > from && e[end - 1] == ' ')
            end--;
        if (part && end > from)
            out[n++] = '.';
        for (unsigned i = from; i < end; i++) {
            uint16_t c = e[i];

            // the first byte of a name that begins with 0xe5 is kept as 0x05, since 0xe5 there
            // marks a slot that is free
            if (i == 0 && c == 0x05)
                c = 0xe5;
            if (c >= 0x80)
                c = cp437[c - 0x80];
            else if (small && c >= 'A' && c <= 'Z')
                c += 32;
            out[n++] = c;
        }
    }
    return n;
}

static uint8_t short_sum(const uint8_t *name)
{
    uint8_t sum = 0;

    for (unsigned i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + name[i]);
    return sum;
}

// Whether a character can stand in a short name as it is.
static int short_char(uint16_t c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           (c > ' ' && c < 0x7f && strchr("$%'-_@~`!(){}^#&", (int)c));
}

// Works out the short name that goes with fs->want. A name that has the shape of a short one,
// with each of its two parts in capitals or in small letters throughout, is stored as that and
// nothing else. Any other is stored as a long name, and what is found here is the stem and
// the extension of the short name it gets as well, which a number is then put into.
static void alias_prepare(struct fat_fs *fs)
{
    const uint16_t *w = fs->want;
    unsigned n = fs->want_len, dot = n, cases = 0, ext_len = 0;
    int plain;

    for (unsigned i = n; i-- > 1;) {
        if (w[i] == '.') {
            dot = i;
            break;
        }
    }
    plain = dot <= 8 && n - dot <= 4;
    memset(fs->short_name, ' ', sizeof fs->short_name);
    memset(fs->ext, ' ', sizeof fs->ext);
    fs->base_len = 0;
    for (unsigned i = 0; i < n; i++) {
        uint16_t c = w[i];
        int in_ext = i > dot;

        if (i == dot)
            continue;
        if (!short_char(c)) {
            plain = 0;
            if (c == ' ' || c == '.')
                continue;
            c = '_';
        } else if (c >= 'a' && c <= 'z') {
            cases |= in_ext ? CASE_EXT : CASE_BASE;
            c -= 32;
        } else if (c >= 'A' && c <= 'Z') {
            cases |= in_ext ? 0x40 : 0x20;
        }
        if (in_ext) {
            if (ext_len < 3)
                fs->ext[ext_len++] = (uint8_t)c;
        } else if (fs->base_len < 8) {
            fs->base[fs->base_len++] = (uint8_t)c;
        }
    }
    if ((cases & 0x28) == 0x28 || (cases & 0x50) == 0x50)
        plain = 0;
    if (!fs->base_len)
        fs->base[fs->base_len++] = '_';
    fs->needs_long = !plain;
    fs->nt_case = cases & (CASE_BASE | CASE_EXT);
    if (plain) {
        memcpy(fs->short_name, fs->base, fs->base_len);
        memcpy(fs->short_name + 8, fs->ext, 3);
    }
}

// How much of the stem a short name keeps before a number of that many digits.
static unsigned alias_stem(const struct fat_fs *fs, unsigned digits)
{
    return fs->base_len < 7 - digits ? fs->base_len : 7 - digits;
}

// Makes the short name STEM~NUMBER.EXT.
static void alias_make(struct fat_fs *fs, uint32_t number)
{
    uint8_t digits[8];
    unsigned count = 0, stem;

    for (uint32_t v = number; v; v /= 10)
        digits[count++] = (uint8_t)('0' + v % 10);
    stem = alias_stem(fs, count);
    memset(fs->short_name, ' ', sizeof fs->short_name);
    memcpy(fs->short_name, fs->base, stem);
    fs->short_name[stem] = '~';
    for (unsigned i = 0; i < count; i++)
        fs->short_name[stem + 1 + i] = digits[count - 1 - i];
    memcpy(fs->short_name + 8, fs->ext, 3);
}

// Notes in fs->alias_used the number of a short name that alias_make() would make, if it is
// one of the 256 from `window` on.
static void alias_note(struct fat_fs *fs, const uint8_t *e, uint32_t window)
{
    unsigned end = 8, start;
    uint32_t number = 0;

    if (memcmp(e + 8, fs->ext, 3) != 0)
        return;
    while (end && e[end - 1] == ' ')
        end--;
    start = end;
    while (start && e[start - 1] >= '0' && e[start - 1] <= '9')
        start--;
    if (start == end || start < 1 || e[start - 1] != '~' || e[start] == '0' || end - start > 6)
        return;
    if (start - 1 != alias_stem(fs, end - start) || memcmp(e, fs->base, start - 1) != 0)
        return;
    for (unsigned i = start; i < end; i++)
        number = number * 10 + (e[i] - '0');
    if (number >= window && number - window < 256)
        fs->alias_used[(number - window) / 8] |= (uint8_t)(1 << (number - window) % 8);
}

// Directories.

// The root directory of FAT16 is a fixed run of sectors before the clusters.
static int fixed_root(const struct fat_fs *fs, const struct fat_node *dir)
{
    return !fs->fat32 && dir == fs->root;
}

static void cursor_drop(struct dir_cursor *c)
{
    if (c->held)
        buf_put(&c->buf);
    c->held = 0;
}

static int cursor_seek(struct fat_fs *fs, struct fat_node *dir, struct dir_cursor *c, uint32_t slot)
{
    uint32_t per = fs->sectors_per_cluster * SLOTS_PER_SECTOR;
    int err;

    c->slot = slot;
    c->cluster = 0;
    c->held = 0;
    if (fixed_root(fs, dir)) {
        c->sector = fs->root_start + slot / SLOTS_PER_SECTOR;
        c->end = slot >= fs->root_sectors * SLOTS_PER_SECTOR;
        return 0;
    }
    err = cluster_at(fs, dir, slot / per, &c->cluster);
    if (err)
        return err;
    c->end = !c->cluster || slot >= DIR_SLOTS_MAX;
    if (!c->end)
        c->sector = cluster_sector(fs, c->cluster) + slot % per / SLOTS_PER_SECTOR;
    return 0;
}

// Gives the slot the cursor is at, which must not be past the end.
static int cursor_slot(struct fat_fs *fs, struct dir_cursor *c, uint8_t **e)
{
    if (!c->held) {
        int err = buf_get(fs->dev, c->sector, 1, BUF_READ, &c->buf);

        if (err)
            return err;
        c->held = 1;
    }
    *e = c->buf.data + c->slot % SLOTS_PER_SECTOR * SLOT_SIZE;
    return 0;
}

static int cursor_next(struct fat_fs *fs, struct fat_node *dir, struct dir_cursor *c)
{
    c->slot++;
    if (c->slot % SLOTS_PER_SECTOR)
        return 0;
    cursor_drop(c);
    if (fixed_root(fs, dir)) {
        c->sector++;
        c->end = c->slot >= fs->root_sectors * SLOTS_PER_SECTOR;
    } else if (c->slot % (fs->sectors_per_cluster * SLOTS_PER_SECTOR)) {
        c->sector++;
    } else {
        uint32_t next;
        int err = chain_next(fs, c->cluster, &next);

        if (err)
            return err;
        // a directory has no more entries than this, however long its chain
        if (!next || c->slot >= DIR_SLOTS_MAX) {
            c->end = 1;
        } else {
            c->cluster = next;
            c->sector = cluster_sector(fs, next);
        }
    }
    return 0;
}

// Whether a slot holds a part of a long name.
static int long_part(const uint8_t *e)
{
    return e[0] && e[0] != SLOT_FREE && (e[11] & ATTR_LONG_MASK) == ATTR_LONG;
}

// Where the thirteen characters of a part of a long name lie in its slot.
static const uint8_t long_at[LONG_UNITS] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

// Reads on from the cursor to the next entry of a file or directory and returns 1, or 0 at
// the end of the entries. The entry's long name, if it has one, is left in fs->lfn. With room
// given, the free slots passed are counted in it, and at the end of the entries the search
// goes on through the unused slots that follow until it has found enough.
static int dir_read(struct fat_fs *fs, struct fat_node *dir, struct dir_cursor *c, struct dir_item *item,
                    struct dir_room *room)
{
    unsigned parts = 0, want = 0;
    uint32_t first = 0;
    uint8_t sum = 0, *e = NULL;
    int ended = 0, err = 0;

    while (!c->end) {
        if (!ended) {
            err = cursor_slot(fs, c, &e);
            if (err)
                break;
            if (e[0] == 0) {
                ended = 1;
                if (room)
                    room->end_mark = c->slot;
                if (!room || room->found != UNKNOWN)
                    break;
            }
        }
        if (ended || e[0] == SLOT_FREE) {
            parts = 0;
            if (room) {
                if (!room->run++)
                    room->start = c->slot;
                if (room->run >= room->need && room->found == UNKNOWN) {
                    room->found = room->start;
                    if (ended)
                        break;
                }
            }
        } else if (long_part(e)) {
            // The parts of a long name come last part first, each with its number and with
            // the sum of the short name they belong to; anything out of turn is no name.
            unsigned number = e[0] & ~(unsigned)SLOT_LAST_LONG;

            if ((e[0] & SLOT_LAST_LONG) && number >= 1 && number <= LONG_PARTS_MAX) {
                parts = want = number;
                sum = e[13];
                first = c->slot;
                fs->lfn[number * LONG_UNITS] = 0;
            }
            if (parts && number && number == want && e[13] == sum) {
                for (unsigned i = 0; i < LONG_UNITS; i++)
                    fs->lfn[(number - 1) * LONG_UNITS + i] = get16(e + long_at[i]);
                want--;
            } else {
                parts = 0;
            }
            if (room)
                room->run = 0;
        } else if ((e[11] & ATTR_LABEL) || e[0] == '.') {
            // the volume's label, and a directory's entries for itself and for its parent
            parts = 0;
            if (room)
                room->run = 0;
        } else {
            unsigned len = 0;

            if (room)
                room->run = 0;
            if (parts && !want && short_sum(e) == sum) {
                while (len < parts * LONG_UNITS && fs->lfn[len])
                    len++;
            } else {
                first = c->slot;
            }
            item->first_slot = first;
            item->slot = c->slot;
            item->sector = c->sector;
            item->long_len = (uint16_t)len;
            memcpy(item->raw, e, SLOT_SIZE);
            err = cursor_next(fs, dir, c);
            if (err)
                break;
            return 1;
        }
        err = cursor_next(fs, dir, c);
        if (err)
            break;
    }
    cursor_drop(c);
    return err;
}

// Whether an entry has the name in fs->want, as its long name or as its short one.
static int item_is(struct fat_fs *fs, const struct dir_item *item)
{
    uint16_t brief[12];

    if (item->long_len && same_name(fs->lfn, item->long_len, fs->want, fs->want_len))
        return 1;
    return same_name(brief, short_units(item->raw, brief), fs->want, fs->want_len);
}

// Whether the name an entry is shown by is fs->want letter for letter.
static int item_spelled(struct fat_fs *fs, const struct dir_item *item)
{
    uint16_t brief[12];
    const uint16_t *shown = item->long_len ? fs->lfn : brief;
    unsigned n = item->long_len ? item->long_len : short_units(item->raw, brief);

    return n == fs->want_len && memcmp(shown, fs->want, n * sizeof *shown) == 0;
}

// Looks for the name in fs->want in a directory.
static int dir_find(struct fat_fs *fs, struct fat_node *dir, struct dir_item *item)
{
    struct dir_cursor c;
    int got = cursor_seek(fs, dir, &c, 0);

    if (got)
        return got;
    while ((got = dir_read(fs, dir, &c, item, NULL)) > 0) {
        if (item_is(fs, item)) {
            cursor_drop(&c);
            return 0;
        }
    }
    return got ? got : -ENOENT;
}

// 1 if a directory has no entries but those for itself and its parent, 0 if it has, or an
// error.
static int dir_empty(struct fat_fs *fs, struct fat_node *dir)
{
    struct dir_cursor c;
    struct dir_item item;
    int got = cursor_seek(fs, dir, &c, 0);

    if (got)
        return got;
    got = dir_read(fs, dir, &c, &item, NULL);
    if (got > 0)
        cursor_drop(&c);
    return got < 0 ? got : !got;
}

static void node_times(struct fat_node *n, uint8_t *e)
{
    unsigned date, time;

    time_to_fat(n->v.mtime, &date, &time);
    put16(e + 22, time);
    put16(e + 24, date);
    time_to_fat(n->v.atime, &date, &time);
    put16(e + 18, date);
}

// Puts what a node has of its file into the file's entry.
static int entry_write(struct fat_fs *fs, struct fat_node *n)
{
    struct buf b;
    uint8_t *e;
    int err;

    if (!n->entry_sector)
        return 0;
    err = buf_get(fs->dev, n->entry_sector, 1, BUF_READ, &b);
    if (err)
        return err;
    e = b.data + n->entry_index * SLOT_SIZE;
    e[11] = n->attr;
    put16(e + 20, n->first >> 16);
    put16(e + 26, n->first);
    // a directory's entry gives no size
    put32(e + 28, S_ISDIR(n->v.mode) ? 0 : (uint32_t)n->v.size);
    node_times(n, e);
    buf_dirty(&b, BUF_META);
    buf_put(&b);
    return 0;
}

static void dir_touch(struct fat_fs *fs, struct fat_node *dir)
{
    dir->v.mtime = dir->v.ctime = ktime_seconds();
    entry_write(fs, dir);
}

// Marks the slots from first to last of a directory as free.
static int dir_clear(struct fat_fs *fs, struct fat_node *dir, uint32_t first, uint32_t last)
{
    struct dir_cursor c;
    int err = cursor_seek(fs, dir, &c, first);

    while (!err && !c.end && c.slot <= last) {
        uint8_t *e;

        err = cursor_slot(fs, &c, &e);
        if (err)
            break;
        e[0] = SLOT_FREE;
        buf_dirty(&c.buf, BUF_META);
        err = cursor_next(fs, dir, &c);
    }
    cursor_drop(&c);
    return err;
}

// Adds an entry with the name in fs->want to a directory; everything of its slot but the name
// is given in item->raw, and item is then filled in for the new entry. One pass over the
// directory finds that no entry has the name already, which numbers the short names like the
// new one have, and where there is room. `skip` is the slot of an entry that is about to be
// removed, and so is in the way of nothing, or UNKNOWN.
static int dir_add(struct fat_fs *fs, struct fat_node *dir, uint32_t skip, struct dir_item *item)
{
    struct dir_room room = { .found = UNKNOWN, .end_mark = UNKNOWN };
    struct dir_cursor c;
    struct dir_item seen;
    uint32_t per = fs->sectors_per_cluster * SLOTS_PER_SECTOR, parts, number = 0, total = 0;
    uint8_t *e, sum;
    int got;

    alias_prepare(fs);
    parts = fs->needs_long ? (fs->want_len + LONG_UNITS - 1) / LONG_UNITS : 0;
    room.need = parts + 1;

    // a second pass, and more, only when the first 255 numbers are all taken
    for (uint32_t window = 0; !number; window += 256) {
        if (window > ALIAS_MAX)
            return -ENOSPC;
        memset(fs->alias_used, 0, sizeof fs->alias_used);
        fs->alias_used[0] = !window;
        got = cursor_seek(fs, dir, &c, 0);
        if (got)
            return got;
        while ((got = dir_read(fs, dir, &c, &seen, window ? NULL : &room)) > 0) {
            if (seen.slot == skip)
                continue;
            if (!window && item_is(fs, &seen)) {
                cursor_drop(&c);
                return -EEXIST;
            }
            alias_note(fs, seen.raw, window);
        }
        if (got)
            return got;
        if (!window)
            total = c.slot;
        if (!fs->needs_long)
            break;
        for (unsigned i = 0; i < 256 && !number; i++) {
            if (!(fs->alias_used[i / 8] & 1 << i % 8))
                number = window + i;
        }
    }
    if (fs->needs_long)
        alias_make(fs, number);

    if (room.found == UNKNOWN) {
        // The search went to the end of the directory, where `total` is the number of its
        // slots and room.run the free ones it ends with: it gets clusters for the rest.
        uint32_t have = room.run;

        if (fixed_root(fs, dir))
            return -ENOSPC;
        room.found = have ? room.start : total;
        for (; have < room.need; have += per, total += per) {
            uint32_t cluster;

            if (total >= DIR_SLOTS_MAX)
                return -ENOSPC;
            got = chain_reach(fs, dir, total / per, &cluster);
            if (!got)
                got = cluster_clear(fs, cluster);
            if (got)
                return got;
        }
    }

    sum = short_sum(fs->short_name);
    got = cursor_seek(fs, dir, &c, room.found);
    for (uint32_t i = 0; !got && i <= parts; i++) {
        got = c.end ? -EIO : cursor_slot(fs, &c, &e);
        if (got)
            break;
        if (i < parts) {
            unsigned number_of = parts - i;

            memset(e, 0, SLOT_SIZE);
            e[0] = (uint8_t)(number_of | (i ? 0 : SLOT_LAST_LONG));
            e[11] = ATTR_LONG;
            e[13] = sum;
            // the name ends with a zero if there is room for one, and ones fill what is left
            for (unsigned u = 0; u < LONG_UNITS; u++) {
                unsigned index = (number_of - 1) * LONG_UNITS + u;

                put16(e + long_at[u], index < fs->want_len ? fs->want[index] : index == fs->want_len ? 0 : 0xffff);
            }
        } else {
            memcpy(item->raw, fs->short_name, sizeof fs->short_name);
            item->raw[12] = fs->needs_long ? 0 : fs->nt_case;
            memcpy(e, item->raw, SLOT_SIZE);
            item->first_slot = room.found;
            item->slot = c.slot;
            item->sector = c.sector;
            item->long_len = 0;
        }
        buf_dirty(&c.buf, BUF_META);
        got = cursor_next(fs, dir, &c);
    }
    // an entry written over the mark of the end has the mark put after it, in case what
    // followed the old one was never cleared
    if (!got && room.end_mark != UNKNOWN && room.found + room.need > room.end_mark && !c.end) {
        got = cursor_slot(fs, &c, &e);
        if (!got && e[0]) {
            e[0] = 0;
            buf_dirty(&c.buf, BUF_META);
        }
    }
    cursor_drop(&c);
    if (!got)
        dir_touch(fs, dir);
    return got;
}

// Fills the slot of a new entry, all but its name.
static void slot_fill(uint8_t *e, uint8_t attr, uint32_t first)
{
    unsigned date, time;

    memset(e, 0, SLOT_SIZE);
    time_to_fat(ktime_seconds(), &date, &time);
    e[11] = attr;
    put16(e + 14, time);
    put16(e + 16, date);
    put16(e + 18, date);
    put16(e + 20, first >> 16);
    put16(e + 22, time);
    put16(e + 24, date);
    put16(e + 26, first);
}

// The cluster a directory's entry for its parent gives, which for the root is 0 whatever
// cluster the root begins in.
static uint32_t parent_cluster(const struct fat_fs *fs, const struct fat_node *parent)
{
    return parent == fs->root ? 0 : parent->first;
}

// Nodes.

static struct fat_node **hash_of(struct fat_fs *fs, uint32_t sector, unsigned index)
{
    return &fs->hash[(sector * SLOTS_PER_SECTOR + index) % HASH_SIZE];
}

static void node_hash(struct fat_fs *fs, struct fat_node *n)
{
    struct fat_node **head = hash_of(fs, n->entry_sector, n->entry_index);

    n->hash_next = *head;
    *head = n;
}

static void node_unhash(struct fat_fs *fs, struct fat_node *n)
{
    struct fat_node **at = hash_of(fs, n->entry_sector, n->entry_index);

    while (*at && *at != n)
        at = &(*at)->hash_next;
    if (*at)
        *at = n->hash_next;
}

static uint32_t mode_of(uint8_t attr)
{
    if (attr & ATTR_DIR)
        return S_IFDIR | 0755;
    return S_IFREG | ((attr & ATTR_RDONLY) ? 0444 : 0644);
}

// Gives the one node there is for the file or directory that an entry of dir is for, with a
// reference; the caller must not put it while it holds the lock, since the last put of a
// file that has been removed takes the lock itself.
static int node_get(struct fat_fs *fs, struct fat_node *dir, const struct dir_item *item, struct fat_node **out)
{
    unsigned index = item->slot % SLOTS_PER_SECTOR;
    const uint8_t *e = item->raw;
    struct fat_node *n;

    for (n = *hash_of(fs, item->sector, index); n; n = n->hash_next) {
        if (n->entry_sector == item->sector && n->entry_index == index)
            break;
    }
    if (!n) {
        n = kzalloc(sizeof *n);
        if (!n)
            return -ENOMEM;
        vnode_init(&n->v, &fat_ops, &fs->mount, mode_of(e[11]));
        // the place of the entry is the one number that no two files share
        n->v.ino = item->sector * SLOTS_PER_SECTOR + index;
        n->v.nlink = 1;
        n->v.size = (e[11] & ATTR_DIR) ? 0 : get32(e + 28);
        n->v.mtime = n->v.ctime = time_from_fat(get16(e + 24), get16(e + 22));
        n->v.atime = get16(e + 18) ? time_from_fat(get16(e + 18), 0) : n->v.mtime;
        n->attr = e[11];
        n->first = get16(e + 26) | (fs->fat32 ? (uint32_t)get16(e + 20) << 16 : 0);
        n->entry_sector = item->sector;
        n->entry_index = (uint8_t)index;
        n->parent = dir;
        vnode_ref(&dir->v);
        node_hash(fs, n);
    }
    vnode_ref(&n->v);
    *out = n;
    return 0;
}

// Takes away a node's entry, after which the node is all there is of the file: nothing finds
// it by a name, and its clusters go when the last reference to it does.
static void node_orphan(struct fat_fs *fs, struct fat_node *n)
{
    node_unhash(fs, n);
    n->entry_sector = 0;
    n->v.nlink = 0;
    n->v.ctime = ktime_seconds();
}

// The operations on files and directories.

static int is_dot(const char *name)
{
    return name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]));
}

static int fat_lookup(struct vnode *dir_v, const char *name, struct vnode **out)
{
    struct fat_fs *fs = fs_of(dir_v);
    struct fat_node *dir = node_of(dir_v), *n = NULL;
    struct dir_item item;
    int err;

    if (is_dot(name)) {
        // the root is its own parent
        n = name[1] && dir->parent ? dir->parent : dir;
        *out = vnode_ref(&n->v);
        return 0;
    }
    mutex_lock(&fs->lock);
    err = want_set(fs, name, 0);
    // a name that is not text is the name of nothing
    if (err == -EINVAL)
        err = -ENOENT;
    if (!err)
        err = dir_find(fs, dir, &item);
    if (!err)
        err = node_get(fs, dir, &item, &n);
    mutex_unlock(&fs->lock);
    if (!err)
        *out = &n->v;
    return err;
}

static int fat_create(struct vnode *dir_v, const char *name, uint32_t mode, uint32_t rdev, struct vnode **out)
{
    struct fat_fs *fs = fs_of(dir_v);
    struct fat_node *dir = node_of(dir_v), *n = NULL;
    struct dir_item item;
    int err;

    (void)rdev;
    // there is no way to say that an entry is for a device, a FIFO or a socket
    if (!S_ISREG(mode))
        return -EPERM;
    mutex_lock(&fs->lock);
    // a directory that has been removed takes nothing new
    err = dir->v.nlink ? want_set(fs, name, 1) : -ENOENT;
    if (!err) {
        slot_fill(item.raw, (uint8_t)(ATTR_ARCHIVE | ((mode & 0222) ? 0 : ATTR_RDONLY)), 0);
        err = dir_add(fs, dir, UNKNOWN, &item);
    }
    if (!err) {
        err = node_get(fs, dir, &item, &n);
        if (err)
            dir_clear(fs, dir, item.first_slot, item.slot);
    }
    mutex_unlock(&fs->lock);
    if (!err)
        *out = &n->v;
    return err;
}

static int fat_mkdir(struct vnode *dir_v, const char *name, uint32_t mode)
{
    struct fat_fs *fs = fs_of(dir_v);
    struct fat_node *dir = node_of(dir_v);
    struct dir_item item;
    struct buf b;
    uint32_t cluster = 0;
    int err;

    (void)mode;
    mutex_lock(&fs->lock);
    err = dir->v.nlink ? want_set(fs, name, 1) : -ENOENT;
    // looked for first, so that a name that is taken does not cost a cluster filled with zeros
    if (!err) {
        err = dir_find(fs, dir, &item);
        err = err == -ENOENT ? 0 : err ? err : -EEXIST;
    }
    if (!err)
        err = cluster_alloc(fs, 0, &cluster);
    if (!err) {
        err = cluster_clear(fs, cluster);
        if (!err)
            err = buf_get(fs->dev, cluster_sector(fs, cluster), 1, BUF_READ, &b);
        if (!err) {
            // its entries for itself and for its parent
            slot_fill(b.data, ATTR_DIR, cluster);
            memset(b.data, ' ', 11);
            b.data[0] = '.';
            slot_fill(b.data + SLOT_SIZE, ATTR_DIR, parent_cluster(fs, dir));
            memset(b.data + SLOT_SIZE, ' ', 11);
            b.data[SLOT_SIZE] = b.data[SLOT_SIZE + 1] = '.';
            buf_dirty(&b, BUF_META);
            buf_put(&b);
            slot_fill(item.raw, ATTR_DIR, cluster);
            err = dir_add(fs, dir, UNKNOWN, &item);
        }
        if (err)
            chain_free(fs, cluster);
    }
    mutex_unlock(&fs->lock);
    return err;
}

static int remove_entry(struct vnode *dir_v, const char *name, int a_dir)
{
    struct fat_fs *fs = fs_of(dir_v);
    struct fat_node *dir = node_of(dir_v), *n = NULL;
    struct dir_item item;
    int err;

    mutex_lock(&fs->lock);
    err = want_set(fs, name, 0);
    if (err == -EINVAL)
        err = -ENOENT;
    if (!err)
        err = dir_find(fs, dir, &item);
    if (!err && !a_dir != !(item.raw[11] & ATTR_DIR))
        err = a_dir ? -ENOTDIR : -EISDIR;
    if (!err)
        err = node_get(fs, dir, &item, &n);
    if (!err && a_dir) {
        err = dir_empty(fs, n);
        err = err < 0 ? err : err ? 0 : -ENOTEMPTY;
    }
    if (!err)
        err = dir_clear(fs, dir, item.first_slot, item.slot);
    if (!err) {
        node_orphan(fs, n);
        dir_touch(fs, dir);
    }
    mutex_unlock(&fs->lock);
    // its clusters are freed by this if nothing has it open
    vnode_put(n ? &n->v : NULL);
    return err;
}

static int fat_unlink(struct vnode *dir_v, const char *name)
{
    return remove_entry(dir_v, name, 0);
}

static int fat_rmdir(struct vnode *dir_v, const char *name)
{
    return remove_entry(dir_v, name, 1);
}

static int fat_rename(struct vnode *from_v, const char *old, struct vnode *to_v, const char *new)
{
    struct fat_fs *fs = fs_of(from_v);
    struct fat_node *from = node_of(from_v), *to = node_of(to_v), *moved = NULL, *victim = NULL, *left = NULL;
    struct dir_item src, dst, added;
    int err, is_dir = 0, taken = 0, itself = 0;

    mutex_lock(&fs->lock);
    err = want_set(fs, old, 0);
    if (err == -EINVAL)
        err = -ENOENT;
    if (!err)
        err = dir_find(fs, from, &src);
    if (!err)
        err = node_get(fs, from, &src, &moved);
    if (!err)
        err = to->v.nlink ? want_set(fs, new, 1) : -ENOENT;
    if (!err) {
        is_dir = S_ISDIR(moved->v.mode);
        err = dir_find(fs, to, &dst);
        taken = !err;
        if (err == -ENOENT)
            err = 0;
    }
    // The new name may be the old entry's own: nothing is to be done then, unless it is
    // spelled with other capitals, which the entry is to have.
    itself = taken && to == from && dst.slot == src.slot;
    if (err || (itself && item_spelled(fs, &dst)))
        goto out;
    if (taken && !itself) {
        err = node_get(fs, to, &dst, &victim);
        if (!err && is_dir != S_ISDIR(victim->v.mode))
            err = is_dir ? -ENOTDIR : -EISDIR;
        if (!err && is_dir) {
            err = dir_empty(fs, victim);
            err = err < 0 ? err : err ? 0 : -ENOTEMPTY;
        }
    }
    // a directory cannot be moved to somewhere inside itself
    for (struct fat_node *up = to; !err && is_dir && up; up = up->parent) {
        if (up == moved)
            err = -EINVAL;
    }
    if (err)
        goto out;

    // The new entry is made before anything is taken away, so that a directory with no room
    // for it leaves everything as it was; the entry it replaces stands in its way no longer.
    memcpy(added.raw, src.raw, SLOT_SIZE);
    err = want_set(fs, new, 1);
    if (!err)
        err = dir_add(fs, to, taken ? dst.slot : UNKNOWN, &added);
    if (!err && victim) {
        err = dir_clear(fs, to, dst.first_slot, dst.slot);
        if (!err)
            node_orphan(fs, victim);
    }
    if (!err)
        err = dir_clear(fs, from, src.first_slot, src.slot);
    if (!err) {
        node_unhash(fs, moved);
        moved->entry_sector = added.sector;
        moved->entry_index = (uint8_t)(added.slot % SLOTS_PER_SECTOR);
        moved->v.ino = added.sector * SLOTS_PER_SECTOR + moved->entry_index;
        moved->v.ctime = ktime_seconds();
        node_hash(fs, moved);
        if (from != to) {
            left = from;
            moved->parent = to;
            vnode_ref(&to->v);
        }
        if (is_dir && from != to) {
            struct buf b;

            // a directory's entry for its parent is its second
            err = buf_get(fs->dev, cluster_sector(fs, moved->first), 1, BUF_READ, &b);
            if (!err) {
                put16(b.data + SLOT_SIZE + 20, parent_cluster(fs, to) >> 16);
                put16(b.data + SLOT_SIZE + 26, parent_cluster(fs, to));
                buf_dirty(&b, BUF_META);
                buf_put(&b);
            }
        }
        dir_touch(fs, from);
    }
out:
    mutex_unlock(&fs->lock);
    vnode_put(moved ? &moved->v : NULL);
    vnode_put(victim ? &victim->v : NULL);
    vnode_put(left ? &left->v : NULL);
    return err;
}

static int fat_readdir(struct vnode *dir_v, uint64_t *pos, struct pimix_dirent *out, char *name)
{
    struct fat_fs *fs = fs_of(dir_v);
    struct fat_node *dir = node_of(dir_v);
    struct dir_cursor c;
    struct dir_item item;
    uint16_t brief[12];
    int got;

    // every directory is given entries for itself and its parent, which the root has none of
    if (*pos < 2) {
        const struct fat_node *n = *pos && dir->parent ? dir->parent : dir;

        strcpy(name, *pos ? ".." : ".");
        out->ino = n->v.ino;
        out->type = PIMIX_DT_DIR;
        (*pos)++;
        return 1;
    }
    if (*pos - 2 >= DIR_SLOTS_MAX)
        return 0;
    mutex_lock(&fs->lock);
    // A position is the slot after an entry that was given out. An entry made there since
    // may have its long name begin before it, and is then given out by its short name.
    got = cursor_seek(fs, dir, &c, (uint32_t)(*pos - 2));
    while (!got && (got = dir_read(fs, dir, &c, &item, NULL)) > 0) {
        int len = item.long_len ? units_to_utf8(fs->lfn, item.long_len, name)
                                : units_to_utf8(brief, short_units(item.raw, brief), name);

        // a name the file layer could not use is not shown
        if (len < 0) {
            got = 0;
            continue;
        }
        out->ino = item.sector * SLOTS_PER_SECTOR + item.slot % SLOTS_PER_SECTOR;
        out->type = (item.raw[11] & ATTR_DIR) ? PIMIX_DT_DIR : PIMIX_DT_REG;
        *pos = (uint64_t)c.slot + 2;
        cursor_drop(&c);
        break;
    }
    mutex_unlock(&fs->lock);
    return got;
}

static long fat_read(struct vnode *v, void *buf, size_t n, uint64_t offset)
{
    struct fat_fs *fs = fs_of(v);
    uint64_t done = 0;
    int err = 0;

    mutex_lock(&fs->lock);
    if (offset < v->size) {
        if (n > v->size - offset)
            n = (size_t)(v->size - offset);
        err = file_io(fs, node_of(v), IO_READ, buf, offset, n, &done);
    }
    mutex_unlock(&fs->lock);
    return done ? (long)done : err;
}

// Gives a file clusters for its first `size` bytes, as far as there are clusters to be had.
static int file_reach(struct fat_fs *fs, struct fat_node *n, uint64_t size, uint32_t *have)
{
    uint32_t need = clusters_for(fs, size), cluster;
    int err = 0;

    *have = clusters_for(fs, n->v.size);
    while (!err && *have < need) {
        err = chain_reach(fs, n, *have, &cluster);
        if (!err)
            (*have)++;
    }
    return err;
}

// The end of every change to a file's contents: a chain that got longer than the file, because
// something failed, is cut back, and the entry is brought up to date.
static void file_changed(struct fat_fs *fs, struct fat_node *n, int err)
{
    if (err)
        chain_trim(fs, n, clusters_for(fs, n->v.size));
    n->v.mtime = n->v.ctime = ktime_seconds();
    n->attr |= ATTR_ARCHIVE;
    entry_write(fs, n);
}

static long fat_write(struct vnode *v, const void *buf, size_t n, uint64_t offset)
{
    struct fat_fs *fs = fs_of(v);
    struct fat_node *node = node_of(v);
    uint64_t end, done = 0;
    uint32_t have;
    int err, io = 0;

    if (!S_ISREG(v->mode))
        return -EINVAL;
    // a file's size has 32 bits
    if (offset >= FILE_MAX)
        return n ? -EFBIG : 0;
    if (n > FILE_MAX - offset)
        n = (size_t)(FILE_MAX - offset);
    if (!n)
        return 0;
    mutex_lock(&fs->lock);
    end = offset + n;
    err = file_reach(fs, node, end, &have);
    // on a volume that is full, as much is written as there were clusters for
    if (end > (uint64_t)have * fs->cluster_bytes)
        end = (uint64_t)have * fs->cluster_bytes;
    if (end > offset) {
        // FAT has no files with holes: what lies between the old end and the new data is
        // written as zeros
        if (offset > v->size)
            io = file_io(fs, node, IO_ZERO, NULL, v->size, offset - v->size, NULL);
        if (!io)
            io = file_io(fs, node, IO_WRITE, (void *)(uintptr_t)buf, offset, end - offset, &done);
        if (done && offset + done > v->size)
            v->size = offset + done;
        if (!err)
            err = io;
    }
    file_changed(fs, node, err);
    mutex_unlock(&fs->lock);
    return done ? (long)done : err;
}

static int fat_truncate(struct vnode *v, uint64_t size)
{
    struct fat_fs *fs = fs_of(v);
    struct fat_node *node = node_of(v);
    uint32_t have;
    int err;

    if (size > FILE_MAX)
        return -EFBIG;
    mutex_lock(&fs->lock);
    if (size <= v->size) {
        err = chain_trim(fs, node, clusters_for(fs, size));
    } else {
        err = file_reach(fs, node, size, &have);
        if (!err)
            err = file_io(fs, node, IO_ZERO, NULL, v->size, size - v->size, NULL);
    }
    if (!err)
        v->size = size;
    file_changed(fs, node, err);
    mutex_unlock(&fs->lock);
    return err;
}

// Of what the file layer may have changed, FAT keeps the times and whether a file may be
// written; the rest is put back as it was.
static int fat_attr_changed(struct vnode *v)
{
    struct fat_fs *fs = fs_of(v);
    struct fat_node *n = node_of(v);
    int owned = v->uid || v->gid, err;

    mutex_lock(&fs->lock);
    v->uid = v->gid = 0;
    if (S_ISREG(v->mode))
        n->attr = (uint8_t)((v->mode & 0222) ? n->attr & ~ATTR_RDONLY : n->attr | ATTR_RDONLY);
    v->mode = mode_of(n->attr);
    err = entry_write(fs, n);
    mutex_unlock(&fs->lock);
    return err ? err : owned ? -EPERM : 0;
}

// Called when nothing refers to a node any more. Each node that goes lets go of its
// directory's, which may then go as well; that is done here in a loop and not by vnode_put(),
// which would come back into this function once for each directory on the way to the root.
static void fat_release(struct vnode *v)
{
    struct fat_fs *fs = fs_of(v);
    struct fat_node *n = node_of(v);

    while (n) {
        struct fat_node *parent = n->parent;

        if (n->v.nlink) {
            node_unhash(fs, n);
        } else if (n->first && !(fs->mount.flags & PIMIX_MS_RDONLY)) {
            // Nothing can find the node while this sleeps: it has no entry and is not among
            // the nodes that are looked up, and nothing in it holds a reference to it.
            mutex_lock(&fs->lock);
            chain_free(fs, n->first);
            mutex_unlock(&fs->lock);
        }
        kfree(n);
        // what vnode_put() does for the last reference, up to calling this function
        if (!parent || --parent->v.refs)
            break;
        parent->v.mount->active--;
        n = parent;
    }
}

static const struct vnode_ops fat_ops = {
    .lookup = fat_lookup,
    .create = fat_create,
    .mkdir = fat_mkdir,
    .unlink = fat_unlink,
    .rmdir = fat_rmdir,
    .rename = fat_rename,
    .readdir = fat_readdir,
    .read = fat_read,
    .write = fat_write,
    .truncate = fat_truncate,
    .attr_changed = fat_attr_changed,
    .release = fat_release,
};

// The volume as a whole.

// Puts the count of free clusters and the place to look for the next one where FAT32 keeps
// them for whoever mounts the volume next.
static void info_write(struct fat_fs *fs)
{
    struct buf b;

    if (!fs->info_sector || buf_get(fs->dev, fs->info_sector, 1, BUF_READ, &b))
        return;
    if (get32(b.data + 488) != fs->free_clusters || get32(b.data + 492) != fs->next_free) {
        put32(b.data + 488, fs->free_clusters);
        put32(b.data + 492, fs->next_free);
        buf_dirty(&b, BUF_META);
    }
    buf_put(&b);
}

// The table's second entry is for no cluster, and one of its bits says that the volume was
// put away in good order: it is cleared while the volume can be written, so that a volume
// found with it clear is known to have been cut off.
static int clean_bit(struct fat_fs *fs, int write, int *clean)
{
    uint32_t bit = fs->fat32 ? 0x08000000 : 0x8000;

    for (unsigned copy = 0; copy < (write ? fs->fat_copies : 1u); copy++) {
        struct buf b;
        uint8_t *p;
        int err = fat_slot(fs, 1, copy, &b, &p);
        uint32_t value;

        if (err)
            return err;
        value = fs->fat32 ? get32(p) : get16(p);
        if (!write) {
            *clean = (value & bit) != 0;
        } else if (!(value & bit) != !*clean) {
            value ^= bit;
            if (fs->fat32)
                put32(p, value);
            else
                put16(p, value);
            buf_dirty(&b, BUF_META);
        }
        buf_put(&b);
    }
    return 0;
}

static void begin_writing(struct fat_fs *fs)
{
    int clean = 1;

    clean_bit(fs, 0, &clean);
    fs->was_clean = (uint8_t)clean;
    if (!clean) {
        kprintf("%s: was not unmounted cleanly; check it with fsck.fat\n", fs->dev->name);
        // the count that was kept is of before whatever was cut off
        fs->free_clusters = UNKNOWN;
        fs->free_counted = 0;
    }
    clean = 0;
    clean_bit(fs, 1, &clean);
}

static void end_writing(struct fat_fs *fs)
{
    int clean = 1;

    // a volume that came without a count is given one, so that this is needed only once
    if (fs->info_sector && fs->free_clusters == UNKNOWN && !fs->errors)
        count_free(fs);
    info_write(fs);
    if (fs->was_clean && !fs->errors)
        clean_bit(fs, 1, &clean);
}

static int fat_sync(struct mount *m)
{
    struct fat_fs *fs = (struct fat_fs *)m;

    mutex_lock(&fs->lock);
    info_write(fs);
    mutex_unlock(&fs->lock);
    return 0;
}

static int fat_remount(struct mount *m, uint32_t flags)
{
    struct fat_fs *fs = (struct fat_fs *)m;
    int err = 0;

    mutex_lock(&fs->lock);
    if (flags & PIMIX_MS_RDONLY)
        end_writing(fs);
    else if (fs->errors)
        err = -EROFS;
    else
        begin_writing(fs);
    mutex_unlock(&fs->lock);
    return err;
}

static void fat_unmount(struct mount *m)
{
    struct fat_fs *fs = (struct fat_fs *)m;

    if (!(m->flags & PIMIX_MS_RDONLY)) {
        mutex_lock(&fs->lock);
        end_writing(fs);
        mutex_unlock(&fs->lock);
    }
    kfree(fs->root);
    kfree(fs);
}

static int fat_statfs(struct mount *m, struct pimix_statfs *st)
{
    struct fat_fs *fs = (struct fat_fs *)m;
    int err = 0;

    mutex_lock(&fs->lock);
    if (!fs->free_counted)
        err = count_free(fs);
    st->bsize = fs->cluster_bytes;
    st->blocks = fs->clusters;
    st->bfree = st->bavail = err ? 0 : fs->free_clusters;
    st->namemax = NAME_UNITS_MAX;
    mutex_unlock(&fs->lock);
    return err;
}

static const struct mount_ops fat_mount_ops = {
    .sync = fat_sync,
    .unmount = fat_unmount,
    .statfs = fat_statfs,
    .remount = fat_remount,
};

static int refuse(struct blockdev *dev, const char *why)
{
    kprintf("%s: FAT, but %s\n", dev->name, why);
    return -ENOTSUP;
}

static int fat_mount(struct blockdev *dev, uint32_t flags, const char *options, struct mount **out)
{
    uint32_t sector_bytes, per_cluster, reserved, copies, root_entries, total, fat_sectors, root_sectors, meta;
    uint32_t clusters, root_cluster, info, ext_flags, version;
    struct fat_fs *fs;
    struct fat_node *root;
    struct buf b;
    int fat32, clean = 1, err;

    (void)options;
    err = buf_get(dev, 0, 1, BUF_READ, &b);
    if (err)
        return err;
    sector_bytes = get16(b.data + 11);
    per_cluster = b.data[13];
    reserved = get16(b.data + 14);
    copies = b.data[16];
    root_entries = get16(b.data + 17);
    total = get16(b.data + 19) ? get16(b.data + 19) : get32(b.data + 32);
    fat_sectors = get16(b.data + 22) ? get16(b.data + 22) : get32(b.data + 36);
    fat32 = !get16(b.data + 22);
    ext_flags = get16(b.data + 40);
    version = get16(b.data + 42);
    root_cluster = get32(b.data + 44);
    info = get16(b.data + 48);
    // The first sector of a volume begins with a jump and ends with a signature, as the
    // first of a whole disk with partitions also does, and between them says how the volume
    // is laid out; numbers there that cannot be right say that this is no FAT volume.
    if (b.data[510] != 0x55 || b.data[511] != 0xaa || (b.data[0] != 0xeb && b.data[0] != 0xe9) ||
        (b.data[21] != 0xf0 && b.data[21] < 0xf8))
        err = -EINVAL;
    buf_put(&b);
    if (err || sector_bytes < 512 || sector_bytes > 4096 || (sector_bytes & (sector_bytes - 1)) || !per_cluster ||
        (per_cluster & (per_cluster - 1)) || !reserved || !copies || copies > 4 || !fat_sectors || !total)
        return -EINVAL;
    root_sectors = (root_entries * SLOT_SIZE + SECTOR_SIZE - 1) / SECTOR_SIZE;
    meta = reserved + copies * fat_sectors + root_sectors;
    if (fat_sectors > total || meta >= total)
        return -EINVAL;
    clusters = (total - meta) / per_cluster;
    if (sector_bytes != SECTOR_SIZE)
        return refuse(dev, "with sectors that are not of 512 bytes");
    // FAT12 and FAT16 are told apart by the number of clusters and by nothing else; FAT32 is
    // taken, as Linux takes it, to be what gives the size of its table in the later place
    if (!fat32 && clusters < 4085)
        return refuse(dev, "FAT12, which only small floppy disks need");
    if ((!fat32 && clusters >= 65525) || fat32 != !root_entries || clusters >= 0x0ffffff5 ||
        (uint64_t)fat_sectors * SECTOR_SIZE / (fat32 ? 4 : 2) < (uint64_t)clusters + 2)
        return -EINVAL;
    if (total > dev->sectors)
        return refuse(dev, "larger than the device it is on");
    if (fat32 && (version || root_cluster < 2 || root_cluster >= clusters + 2))
        return refuse(dev, "of a version or with a root directory that is not known");

    fs = kzalloc(sizeof *fs);
    root = kzalloc(sizeof *root);
    if (!fs || !root) {
        kfree(fs);
        kfree(root);
        return -ENOMEM;
    }
    fs->mount.ops = &fat_mount_ops;
    fs->mount.flags = flags & PIMIX_MS_RDONLY;
    list_init(&fs->mount.link);
    fs->lock = (struct mutex)MUTEX_INIT(fs->lock);
    fs->dev = dev;
    fs->fat32 = (uint8_t)fat32;
    fs->sectors_per_cluster = per_cluster;
    fs->cluster_bytes = per_cluster * SECTOR_SIZE;
    fs->fat_start = reserved;
    fs->fat_sectors = fat_sectors;
    fs->fat_copies = (uint8_t)copies;
    // FAT32 can say that one copy of the table is the one in use and the rest are not kept up
    if (fat32 && (ext_flags & 0x80) && (ext_flags & 15) < copies) {
        fs->fat_start += (ext_flags & 15) * fat_sectors;
        fs->fat_copies = 1;
    }
    fs->root_start = reserved + copies * fat_sectors;
    fs->root_sectors = root_sectors;
    fs->data_start = meta;
    fs->clusters = clusters;
    fs->free_clusters = UNKNOWN;
    fs->next_free = 2;
    fs->root = root;
    vnode_init(&root->v, &fat_ops, &fs->mount, S_IFDIR | 0755);
    root->v.ino = 1;
    root->v.nlink = 1;
    root->attr = ATTR_DIR;
    root->first = fat32 ? root_cluster : 0;
    fs->mount.root = vnode_ref(&root->v);

    err = clean_bit(fs, 0, &clean);
    fs->was_clean = (uint8_t)clean;
    if (!err && fat32 && info && info < reserved)
        err = buf_get(dev, info, 1, BUF_READ, &b);
    else
        info = 0;
    if (err) {
        kfree(root);
        kfree(fs);
        return err;
    }
    if (info) {
        if (get32(b.data) == 0x41615252 && get32(b.data + 484) == 0x61417272 && get32(b.data + 508) == 0xaa550000) {
            fs->info_sector = info;
            // the count is of when the volume was last put away, if it was
            if (clean && get32(b.data + 488) <= clusters)
                fs->free_clusters = get32(b.data + 488);
            if (valid(fs, get32(b.data + 492)))
                fs->next_free = get32(b.data + 492);
        }
        buf_put(&b);
    }
    if (!(flags & PIMIX_MS_RDONLY))
        begin_writing(fs);
    *out = &fs->mount;
    return 0;
}

const struct fs_type fat_type = { .name = "vfat", .needs_device = 1, .mount = fat_mount };
