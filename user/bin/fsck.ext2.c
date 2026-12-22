// fsck.ext2: checks an ext2 file system, and puts right what a power cut or a pulled card left
// wrong in it.
//
//   fsck.ext2 [-p|-y|-n] [-f] [-b SUPERBLOCK] DEVICE
//
// -y repairs everything without asking, -p does the same and says less, and -n changes
// nothing. A file system marked clean is checked only with -f. -b takes the superblock and
// group descriptors from a copy, given as its block number (8193 with blocks of 1024 bytes,
// 32768 with 4096). The exit status is fsck's: 0 for nothing wrong, 1 for errors put right, 4
// for errors left, 8 for a check that could not be made and 16 for a wrong command line.
//
// Memory: a bit for every block (two more while blocks claimed twice are dealt with), a byte
// for every inode, 20 bytes for every directory, and nine buffers of one block. That is about
// 100 KB for each gigabyte with 4 KB blocks and an inode for every 16 KB.
//
// The checks are made in the order e2fsck makes them, and are meant to leave a file system
// that e2fsck finds nothing wrong with:
//   1. every inode: its kind, its blocks (out of range, claimed twice), its size
//   2. every directory: its entries, and what they lead to
//   3. that every directory can be reached from the root; those that cannot go to lost+found
//   4. link counts; files in no directory go to lost+found
//   5. the maps of blocks and inodes in use, and the counts of free ones

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ext2.h"

#define EXIT_FIXED  1
#define EXIT_LEFT   4
#define EXIT_FAILED 8
#define EXIT_USAGE  16

// an inode with more bad block addresses than this is given up
#define BAD_BLOCKS_MAX 12
// the count of links kept in an inode's byte goes this high, and further in a table
#define LINKS_IN_BYTE 31u
// ext4's marks on a group that has not been written yet
#define GROUP_UNINIT 3
// the marks an inode can have in ext2 that e2fsck has nothing against
#define KNOWN_FLAGS 0x0003d7ffu
#define FIXED_FLAGS 0x00000030u

enum { ASK, YES, NO };
// What a pass over an inode's block addresses is for.
enum { CLAIM, COPY, RECOUNT };

// What is remembered of each directory between the passes.
struct dir {
    uint32_t ino;
    // the directory that has an entry for this one, and what this one's ".." says
    uint32_t parent;
    uint32_t dotdot;
    // marks the directories met on one walk towards the root
    uint32_t walk;
    uint16_t links;
    // known to lead to the root
    uint8_t done;
    // has an index of its names, as Linux gives a large directory
    uint8_t indexed;
};

struct extra_links {
    uint32_t ino;
    uint32_t links;
};

// A block of extended attributes, which several inodes may share.
struct ea_block {
    uint32_t block;
    uint32_t users;
    uint32_t recorded;
};

// The state of one pass over an inode's block addresses.
struct walk {
    uint32_t ino;
    int what;
    // a directory's blocks have no gaps between them
    int is_dir;
    // takes the blocks as they are and changes nothing, for the inodes the file system keeps
    // for itself
    int quiet;
    // a gap has been met, after which a directory has no more blocks
    int cut;
    unsigned bad;
    // whether blocks shared with another inode are to be copied: -1 until it has been asked
    int copy;
    uint32_t count;
    int64_t last;
};

static const char *device;
static int fd, writable, answer = ASK, preen;
static unsigned fixed, left;
static uint32_t now;

static struct ext2_super sb;
static struct ext2_group *gd;
static uint32_t block_size, per_block_addresses, sectors_per_block, group_count, inode_size, inodes_per_block;
static uint32_t table_blocks, gdt_blocks, first_ino, reserved_gdt, resize_dind;
static uint64_t max_file_size;
static unsigned long need_kb;
static int gd_dirty, from_copy, recount, drop_indexes, large_files, rootless;

static uint8_t *found;
// Bytes that are mostly 0, kept in pieces that take no memory until something else is put in
// them, so that what checking takes goes by the files there are and not by the partition's size.
#define PIECE 1024
struct sparse {
    uint8_t **piece;
};
// a bit for each block claimed twice, and for those of them met since; a byte for each inode
static struct sparse shared, shared_first, istate;
static uint32_t shared_count;
static struct dir *dirs;
static uint32_t dir_count, dir_room;
static struct extra_links *extras;
static uint32_t extra_count;
static struct ea_block *eas;
static uint32_t ea_count, ea_room;
static uint32_t lost_found_ino;

static uint8_t *itable, *dbuf, *tables[3], *map_buf[3], *spare;
static uint32_t itable_block, map_block[3];
static int itable_dirty;

static void failed(const char *fmt, ...)
{
    va_list ap;

    fflush(stdout);
    fprintf(stderr, "fsck.ext2: %s: ", device);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(EXIT_FAILED);
}

static void *get_memory(size_t n)
{
    void *p = calloc(1, n ? n : 1);

    if (!p)
        failed("not enough memory: checking this file system can take up to %lu KB", need_kb);
    return p;
}

static void read_at(uint64_t offset, void *buf, size_t n)
{
    char *p = buf;

    while (n) {
        ssize_t got = pread(fd, p, n, (off_t)offset);

        if (got <= 0)
            failed("read at byte %llu: %s", (unsigned long long)offset, got < 0 ? strerror(errno) : "end of device");
        p += got;
        offset += (uint64_t)got;
        n -= (size_t)got;
    }
}

static void write_at(uint64_t offset, const void *buf, size_t n)
{
    const char *p = buf;

    if (!writable)
        return;
    while (n) {
        ssize_t put = pwrite(fd, p, n, (off_t)offset);

        if (put <= 0)
            failed("write at byte %llu: %s", (unsigned long long)offset, put < 0 ? strerror(errno) : "no room");
        p += put;
        offset += (uint64_t)put;
        n -= (size_t)put;
    }
}

static void rd(uint32_t block, void *buf)
{
    read_at((uint64_t)block * block_size, buf, block_size);
}

static void wr(uint32_t block, const void *buf)
{
    // an indirect block that is kept for looking blocks up in must be read again
    for (int i = 0; i < 3; i++) {
        if (map_block[i] == block)
            map_block[i] = 0;
    }
    write_at((uint64_t)block * block_size, buf, block_size);
}

// Says what is wrong and finds out whether it is to be put right.
static int fix(const char *fmt, ...)
{
    char line[32];
    va_list ap;
    int yes = answer == YES;

    printf("%s: ", device);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (answer == ASK) {
        printf(". Fix? (y, n, or a for this and all that follow) ");
        fflush(stdout);
        if (fgets(line, sizeof line, stdin)) {
            yes = line[0] == 'y' || line[0] == 'Y' || line[0] == 'a' || line[0] == 'A';
            if (line[0] == 'a' || line[0] == 'A')
                answer = YES;
        }
    } else {
        printf(yes ? ": fixed\n" : ": not fixed\n");
    }
    if (yes)
        fixed++;
    else
        left++;
    return yes;
}

static int test_bit(const uint8_t *map, uint32_t n)
{
    return map[n / 8] >> (n % 8) & 1;
}

static void set_bit(uint8_t *map, uint32_t n)
{
    map[n / 8] |= (uint8_t)(1u << (n % 8));
}

static uint8_t sparse_get(const struct sparse *s, uint32_t at)
{
    const uint8_t *piece = s->piece ? s->piece[at / PIECE] : NULL;

    return piece ? piece[at % PIECE] : 0;
}

static uint8_t *sparse_at(struct sparse *s, uint32_t at)
{
    uint8_t **piece = &s->piece[at / PIECE];

    if (!*piece)
        *piece = get_memory(PIECE);
    return &(*piece)[at % PIECE];
}

static void sparse_new(struct sparse *s, uint32_t bytes)
{
    s->piece = get_memory((bytes / PIECE + 1) * sizeof *s->piece);
}

static uint8_t state_of(uint32_t ino)
{
    return sparse_get(&istate, ino);
}

static uint8_t *state_at(uint32_t ino)
{
    return sparse_at(&istate, ino);
}

static int test_sparse(const struct sparse *s, uint32_t n)
{
    return sparse_get(s, n / 8) >> (n % 8) & 1;
}

static void set_sparse(struct sparse *s, uint32_t n)
{
    *sparse_at(s, n / 8) |= (uint8_t)(1u << (n % 8));
}

static uint32_t group_start(uint32_t group)
{
    return sb.first_data_block + group * sb.blocks_per_group;
}

static uint32_t group_size(uint32_t group)
{
    uint32_t rest = sb.blocks_count - group_start(group);

    return rest < sb.blocks_per_group ? rest : sb.blocks_per_group;
}

// Whether a block holds the file system's own records: a superblock, group descriptors, a
// bitmap or inodes.
static int is_record(uint32_t block)
{
    uint32_t g = (block - sb.first_data_block) / sb.blocks_per_group;

    if (ext2_group_has_super(&sb, g) && block < group_start(g) + 1 + gdt_blocks + reserved_gdt)
        return 1;
    if (block == gd[g].block_bitmap || block == gd[g].inode_bitmap)
        return 1;
    return block >= gd[g].inode_table && block < gd[g].inode_table + table_blocks;
}

static int in_range(uint32_t block)
{
    return block >= sb.first_data_block && block < sb.blocks_count;
}

// Whether a block is one a file can have.
static int legal(uint32_t block)
{
    return in_range(block) && !is_record(block) && block != resize_dind;
}

// Inodes are read and written through the one block of an inode table that is kept, so going
// through them in order reads each block once.
static void flush_inodes(void)
{
    if (itable_dirty)
        wr(itable_block, itable);
    itable_dirty = 0;
}

static struct ext2_inode *inode_at(uint32_t ino)
{
    uint32_t group = (ino - 1) / sb.inodes_per_group, index = (ino - 1) % sb.inodes_per_group;
    uint32_t block = gd[group].inode_table + index / inodes_per_block;

    if (block != itable_block) {
        flush_inodes();
        rd(block, itable);
        itable_block = block;
    }
    return (struct ext2_inode *)(itable + (size_t)(index % inodes_per_block) * inode_size);
}

static void get_inode(uint32_t ino, struct ext2_inode *in)
{
    memcpy(in, inode_at(ino), sizeof *in);
}

static void put_inode(uint32_t ino, const struct ext2_inode *in)
{
    memcpy(inode_at(ino), in, sizeof *in);
    itable_dirty = 1;
}

// e2fsck reads a time of deletion lower than the number of inodes as a link in ext3's list of
// inodes to be deleted, so a clock that was never set must not give one.
static uint32_t deletion_time(void)
{
    return now < sb.inodes_count ? sb.inodes_count : now;
}

// Marks an inode deleted, as removing its last name would have.
static void clear_inode(uint32_t ino, struct ext2_inode *in)
{
    // the blocks already taken as this inode's are found again from the inodes that are left
    if (in->blocks || in->file_acl)
        recount = 1;
    in->links_count = 0;
    in->dtime = deletion_time();
    put_inode(ino, in);
    *state_at(ino) = 0;
}

static uint8_t type_of(uint16_t mode)
{
    switch (mode & EXT2_S_IFMT) {
    case EXT2_S_IFREG: return EXT2_FT_REG;
    case EXT2_S_IFDIR: return EXT2_FT_DIR;
    case EXT2_S_IFCHR: return EXT2_FT_CHR;
    case EXT2_S_IFBLK: return EXT2_FT_BLK;
    case EXT2_S_IFIFO: return EXT2_FT_FIFO;
    case EXT2_S_IFSOCK: return EXT2_FT_SOCK;
    case EXT2_S_IFLNK: return EXT2_FT_LNK;
    default: return 0;
    }
}

static uint8_t kind(uint32_t ino)
{
    return state_of(ino) & 7;
}

// Whether an inode's block addresses are addresses: a symbolic link short enough has its text
// in their place, and a device its numbers.
static int has_block_list(const struct ext2_inode *in)
{
    uint8_t type = type_of(in->mode);

    return type == EXT2_FT_REG || type == EXT2_FT_DIR || (type == EXT2_FT_LNK && in->size >= sizeof in->block);
}

// Directories.

static struct dir *dir_find(uint32_t ino)
{
    uint32_t low = 0, high = dir_count;

    while (low < high) {
        uint32_t mid = low + (high - low) / 2;

        if (dirs[mid].ino == ino)
            return &dirs[mid];
        if (dirs[mid].ino < ino)
            low = mid + 1;
        else
            high = mid;
    }
    return NULL;
}

// Adds a directory to the table, which is kept in the order of the inode numbers; any
// pointer into the table is of no use afterwards.
static struct dir *dir_add(uint32_t ino)
{
    uint32_t at = dir_count;

    if (dir_count == dir_room) {
        dir_room = dir_room ? dir_room * 2 : 64;
        dirs = realloc(dirs, dir_room * sizeof *dirs);
        if (!dirs)
            failed("not enough memory for %u directories", (unsigned)dir_room);
    }
    while (at > 0 && dirs[at - 1].ino > ino)
        at--;
    memmove(&dirs[at + 1], &dirs[at], (dir_count - at) * sizeof *dirs);
    memset(&dirs[at], 0, sizeof *dirs);
    dirs[at].ino = ino;
    dir_count++;
    return &dirs[at];
}

static struct extra_links *extra_find(uint32_t ino)
{
    for (uint32_t i = 0; i < extra_count; i++) {
        if (extras[i].ino == ino)
            return &extras[i];
    }
    return NULL;
}

// Counts a name found for an inode.
static void count_link(uint32_t ino)
{
    struct dir *d = kind(ino) == EXT2_FT_DIR ? dir_find(ino) : NULL;
    struct extra_links *e;

    if (d) {
        if (d->links < UINT16_MAX)
            d->links++;
        return;
    }
    if ((state_of(ino) >> 3) < LINKS_IN_BYTE - 1) {
        *state_at(ino) += 8;
        return;
    }
    e = extra_find(ino);
    if (!e) {
        extras = realloc(extras, (extra_count + 1) * sizeof *extras);
        if (!extras)
            failed("not enough memory");
        e = &extras[extra_count++];
        e->ino = ino;
        e->links = LINKS_IN_BYTE - 1;
        *state_at(ino) |= (uint8_t)(LINKS_IN_BYTE << 3);
    }
    e->links++;
}

static void uncount_link(uint32_t ino)
{
    struct dir *d = kind(ino) == EXT2_FT_DIR ? dir_find(ino) : NULL;
    struct extra_links *e = extra_find(ino);

    if (d)
        d->links -= d->links ? 1 : 0;
    else if (e)
        e->links--;
    else if (state_of(ino) >> 3)
        *state_at(ino) -= 8;
}

static uint32_t links_of(uint32_t ino)
{
    struct dir *d = kind(ino) == EXT2_FT_DIR ? dir_find(ino) : NULL;
    struct extra_links *e;

    if (d)
        return d->links;
    e = (state_of(ino) >> 3) == LINKS_IN_BYTE ? extra_find(ino) : NULL;
    return e ? e->links : (uint32_t)(state_of(ino) >> 3);
}

// Blocks.

static void note_shared(uint32_t block)
{
    if (!shared.piece)
        sparse_new(&shared, sb.blocks_count / 8);
    if (!test_sparse(&shared, block))
        shared_count++;
    set_sparse(&shared, block);
}

// Gives a block nothing has claimed, as near to goal as there is one, or 0.
static uint32_t alloc_block(uint32_t goal)
{
    uint32_t start = in_range(goal) ? group_start((goal - sb.first_data_block) / sb.blocks_per_group)
                                    : sb.first_data_block;

    for (int pass = 0; pass < 2; pass++) {
        uint32_t from = pass ? sb.first_data_block : start, to = pass ? start : sb.blocks_count;

        for (uint32_t b = from; b < to; b++) {
            // a byte with every bit set has nothing free in it
            if (b % 8 == 0 && to - b >= 8 && found[b / 8] == 0xff) {
                b += 7;
                continue;
            }
            if (!test_bit(found, b)) {
                set_bit(found, b);
                return b;
            }
        }
    }
    return 0;
}

static struct ea_block *ea_find(uint32_t block)
{
    for (uint32_t i = 0; i < ea_count; i++) {
        if (eas[i].block == block)
            return &eas[i];
    }
    return NULL;
}

// Takes an inode's block of extended attributes as in use; 0 if it is not such a block.
static int claim_ea(uint32_t block)
{
    struct ea_block *e = ea_find(block);
    struct ext2_ea_header *h = (struct ext2_ea_header *)spare;

    if (e) {
        e->users++;
        return 1;
    }
    if (!legal(block) || test_bit(found, block))
        return 0;
    rd(block, spare);
    if (h->magic != EXT2_EA_MAGIC || h->blocks != 1)
        return 0;
    if (ea_count == ea_room) {
        ea_room = ea_room ? ea_room * 2 : 16;
        eas = realloc(eas, ea_room * sizeof *eas);
        if (!eas)
            failed("not enough memory");
    }
    eas[ea_count].block = block;
    eas[ea_count].users = 1;
    eas[ea_count].recorded = h->refcount;
    ea_count++;
    set_bit(found, block);
    return 1;
}

// Gives an inode a copy of a block that another inode has as well.
static int copy_block(struct walk *w, uint32_t *p)
{
    uint32_t fresh;

    if (w->copy < 0)
        w->copy = fix("inode %u has blocks that another file has too, and needs copies of its own", (unsigned)w->ino);
    if (!w->copy)
        return 0;
    fresh = alloc_block(*p);
    if (!fresh) {
        printf("%s: no room to copy block %u for inode %u\n", device, (unsigned)*p, (unsigned)w->ino);
        left++;
        return 0;
    }
    rd(*p, spare);
    wr(fresh, spare);
    *p = fresh;
    return 1;
}

// Deals with one block address of an inode, of a data block at the logical block given or of
// an indirect block (-1); returns whether it changed the address.
static int visit(struct walk *w, uint32_t *p, int64_t logical)
{
    uint32_t block = *p;

    if (!block) {
        w->cut = 1;
        return 0;
    }
    if (w->what == COPY) {
        if (!legal(block) || !test_sparse(&shared, block))
            return 0;
        // the first inode met with a shared block keeps it
        if (!test_sparse(&shared_first, block) || w->quiet) {
            set_sparse(&shared_first, block);
            return 0;
        }
        return copy_block(w, p);
    }
    if (w->what == RECOUNT || w->quiet) {
        if (!legal(block)) {
            w->bad++;
            return 0;
        }
    } else if (w->is_dir && w->cut) {
        if (!fix("directory inode %u has a block after a gap in its blocks, which is let go", (unsigned)w->ino))
            return 0;
        *p = 0;
        return 1;
    } else if (!legal(block)) {
        // an inode full of nonsense is cleared as a whole, and its addresses not gone through
        if (++w->bad > BAD_BLOCKS_MAX)
            return 0;
        if (!fix("inode %u has block %u, which is %s", (unsigned)w->ino, (unsigned)block,
                 in_range(block) ? "one of the file system's own" : "outside the file system"))
            return 0;
        *p = 0;
        w->cut = 1;
        return 1;
    }
    if (!test_bit(found, block))
        set_bit(found, block);
    else if (w->what == CLAIM)
        note_shared(block);
    w->count++;
    if (logical > w->last)
        w->last = logical;
    return 0;
}

static int visit_indirect(struct walk *w, uint32_t *p, int level, uint64_t base)
{
    int changed = visit(w, p, -1), changed_below = 0;
    uint32_t *table = (uint32_t *)tables[level - 1];
    uint64_t span = 1;

    if (!*p || !legal(*p))
        return changed;
    for (int i = 1; i < level; i++)
        span *= per_block_addresses;
    rd(*p, table);
    for (uint32_t i = 0; i < per_block_addresses; i++) {
        if (level == 1)
            changed_below |= visit(w, &table[i], (int64_t)(base + i));
        else
            changed_below |= visit_indirect(w, &table[i], level - 1, base + i * span);
    }
    if (changed_below)
        wr(*p, table);
    return changed;
}

// Goes through every block address of an inode; returns whether one in the inode changed.
static int walk_blocks(struct walk *w, struct ext2_inode *in)
{
    uint64_t n = per_block_addresses;
    int changed = 0;

    w->last = -1;
    w->copy = -1;
    for (int i = 0; i < EXT2_NDIR; i++)
        changed |= visit(w, &in->block[i], i);
    changed |= visit_indirect(w, &in->block[EXT2_IND], 1, EXT2_NDIR);
    changed |= visit_indirect(w, &in->block[EXT2_DIND], 2, EXT2_NDIR + n);
    changed |= visit_indirect(w, &in->block[EXT2_TIND], 3, EXT2_NDIR + n + n * n);
    return changed;
}

// The block that holds a file's logical block, or 0 where there is none.
static uint32_t bmap(const struct ext2_inode *in, uint64_t logical)
{
    uint64_t n = per_block_addresses;
    uint32_t block;
    int level;

    if (logical < EXT2_NDIR) {
        block = in->block[logical];
        return legal(block) ? block : 0;
    }
    logical -= EXT2_NDIR;
    if (logical < n) {
        level = 1;
    } else if (logical < n + n * n) {
        logical -= n;
        level = 2;
    } else {
        logical -= n + n * n;
        level = 3;
    }
    block = in->block[EXT2_IND + level - 1];
    while (level > 0 && legal(block)) {
        uint64_t span = 1;

        for (int i = 1; i < level; i++)
            span *= n;
        if (map_block[level - 1] != block) {
            rd(block, map_buf[level - 1]);
            map_block[level - 1] = block;
        }
        block = ((uint32_t *)map_buf[level - 1])[logical / span];
        logical %= span;
        level--;
    }
    return level == 0 && legal(block) ? block : 0;
}

// Marks the blocks of the file system's own records as in use.
static void mark_records(void)
{
    for (uint32_t g = 0; g < group_count; g++) {
        uint32_t start = group_start(g);

        if (ext2_group_has_super(&sb, g)) {
            for (uint32_t b = start; b < start + 1 + gdt_blocks + reserved_gdt && b < sb.blocks_count; b++)
                set_bit(found, b);
        }
        set_bit(found, gd[g].block_bitmap);
        set_bit(found, gd[g].inode_bitmap);
        for (uint32_t b = 0; b < table_blocks; b++)
            set_bit(found, gd[g].inode_table + b);
    }
    if (resize_dind)
        set_bit(found, resize_dind);
}

// Pass 1.

// The resize_inode feature keeps blocks after the group descriptors for them to grow into and
// lists the blocks from inode 7; nothing here grows a file system, so a list that is damaged
// is done away with and the blocks given back.
static void check_resize(void)
{
    uint32_t *dind = (uint32_t *)tables[1], *ind = (uint32_t *)tables[0];
    struct ext2_inode in;
    uint32_t block, copies = 0;
    int ok, used = 0;

    get_inode(EXT2_RESIZE_INO, &in);
    for (int i = 0; i < EXT2_N_BLOCKS; i++)
        used |= i != EXT2_DIND && in.block[i];
    block = in.block[EXT2_DIND];
    if (!(sb.feature_compat & EXT2_COMPAT_RESIZE_INODE)) {
        if ((used || block || sb.reserved_gdt_blocks) &&
            fix("blocks are kept for growing the file system, which it is not marked as having")) {
            memset(&in, 0, sizeof in);
            put_inode(EXT2_RESIZE_INO, &in);
            sb.reserved_gdt_blocks = 0;
        }
        return;
    }
    for (uint32_t g = 1; g < group_count; g++)
        copies += ext2_group_has_super(&sb, g) != 0;
    // e2fsck counts the kept blocks and the copies of each as the inode's, besides the block
    // that lists them
    ok = !used && in.links_count && type_of(in.mode) == EXT2_FT_REG && in_range(block) && !is_record(block) &&
         sb.reserved_gdt_blocks <= per_block_addresses &&
         in.blocks == (1 + sb.reserved_gdt_blocks * (1 + copies)) * sectors_per_block;
    if (ok) {
        uint32_t first = sb.first_data_block + 1 + gdt_blocks;

        rd(block, dind);
        for (uint32_t i = 0; ok && i < per_block_addresses; i++) {
            // the list has each kept block at the place it would have as a descriptor block
            uint32_t nth = (i + per_block_addresses - gdt_blocks % per_block_addresses) % per_block_addresses, n = 0;

            if (dind[i] != (nth < sb.reserved_gdt_blocks ? first + nth : 0))
                ok = 0;
            if (!ok || !dind[i])
                continue;
            // and each kept block lists the block at its place in every group with a superblock
            rd(dind[i], ind);
            for (uint32_t g = 1; g < group_count; g++) {
                if (ext2_group_has_super(&sb, g) && ind[n++] != dind[i] + g * sb.blocks_per_group)
                    ok = 0;
            }
            for (; n < per_block_addresses; n++)
                ok &= ind[n] == 0;
        }
    }
    if (ok) {
        resize_dind = block;
    } else if (fix("the list of the blocks kept for growing the file system is damaged, and they are given back")) {
        memset(&in, 0, sizeof in);
        put_inode(EXT2_RESIZE_INO, &in);
        sb.feature_compat &= ~(uint32_t)EXT2_COMPAT_RESIZE_INODE;
        sb.reserved_gdt_blocks = 0;
        reserved_gdt = 0;
    }
}

// Inode 1 lists blocks that failed, which are kept away from files as if they were one's.
static unsigned bad_block_list(struct ext2_inode *in, int what)
{
    struct walk w = { .ino = EXT2_BAD_INO, .what = what, .quiet = 1 };

    walk_blocks(&w, in);
    return w.bad;
}

static void reserved_inode(uint32_t ino, struct ext2_inode *in)
{
    int used = 0;

    for (int i = 0; i < EXT2_N_BLOCKS; i++)
        used |= in->block[i] != 0;
    if (ino == EXT2_BAD_INO) {
        if ((in->mode || in->uid || in->gid || in->links_count || in->flags || in->file_acl || bad_block_list(in, CLAIM)) &&
            fix("the list of blocks that failed, in inode 1, is damaged and is emptied")) {
            memset(in, 0, sizeof *in);
            put_inode(ino, in);
            recount = 1;
        }
    } else if (ino != EXT2_RESIZE_INO &&
               (in->mode || in->links_count || in->size || in->blocks || in->flags || in->file_acl || in->dir_acl || used) &&
               fix("inode %u, which nothing in ext2 uses, has something in it and is emptied", (unsigned)ino)) {
        memset(in, 0, sizeof *in);
        put_inode(ino, in);
    }
}

// Whether a symbolic link's inode is as it should be; a short one has its text in the inode
// where the block addresses would be, and a long one has one block.
static int symlink_ok(const struct ext2_inode *in)
{
    size_t room, length;
    const char *text;

    if (!in->size || in->dir_acl)
        return 0;
    if (in->size < sizeof in->block) {
        text = (const char *)in->block;
        room = sizeof in->block;
    } else {
        for (int i = 1; i < EXT2_N_BLOCKS; i++) {
            if (in->block[i])
                return 0;
        }
        if (!legal(in->block[0]))
            return 0;
        rd(in->block[0], spare);
        text = (const char *)spare;
        room = block_size;
    }
    for (length = 0; length < room && text[length]; length++)
        ;
    return length < room && length == in->size;
}

// An inode larger than ext2's first 128 bytes says how much of the rest is in use, and with a
// length there cannot be the rest is not to be made sense of.
static void check_extra(uint32_t ino)
{
    uint8_t *raw = (uint8_t *)inode_at(ino);
    unsigned used = inode_size > EXT2_OLD_INODE_SIZE ? raw[128] | raw[129] << 8 : 0;

    if (used && (used < 4 || used % 4 || used > inode_size - EXT2_OLD_INODE_SIZE) &&
        fix("inode %u has nonsense after its first 128 bytes, which is zeroed", (unsigned)ino)) {
        memset(raw + EXT2_OLD_INODE_SIZE, 0, inode_size - EXT2_OLD_INODE_SIZE);
        itable_dirty = 1;
    }
}

static void check_inode(uint32_t ino)
{
    struct walk w = { .ino = ino, .what = CLAIM, .last = -1 };
    struct ext2_inode in;
    uint32_t ea_blocks = 0, sectors;
    int changed = 0;
    uint8_t type;

    get_inode(ino, &in);
    if (ino < first_ino && ino != EXT2_ROOT_INO) {
        reserved_inode(ino, &in);
        return;
    }
    if (in.links_count || ino == EXT2_ROOT_INO)
        check_extra(ino);
    // the root is in use whatever its count of names says
    if (!in.links_count && ino != EXT2_ROOT_INO) {
        if (in.mode && !in.dtime) {
            if (fix("inode %u was deleted and has no time of deletion", (unsigned)ino)) {
                in.dtime = deletion_time();
                put_inode(ino, &in);
            }
        } else if (in.dtime && in.dtime < sb.inodes_count &&
                   fix("inode %u has a time of deletion that Linux takes for something else", (unsigned)ino)) {
            in.dtime = deletion_time();
            put_inode(ino, &in);
        }
        return;
    }
    type = type_of(in.mode);
    if (!type) {
        if (fix("inode %u is of no kind there is (mode %o) and is cleared", (unsigned)ino, (unsigned)in.mode))
            clear_inode(ino, &in);
        return;
    }
    if (in.flags & (EXT4_EXTENTS_FL | EXT4_INLINE_DATA_FL)) {
        if (fix("inode %u keeps its contents in a way ext2 does not have and is cleared", (unsigned)ino))
            clear_inode(ino, &in);
        return;
    }
    if (type == EXT2_FT_LNK && !symlink_ok(&in)) {
        if (fix("inode %u is a symbolic link whose text is damaged and is cleared", (unsigned)ino))
            clear_inode(ino, &in);
        return;
    }
    if (type >= EXT2_FT_CHR && type <= EXT2_FT_SOCK && (in.flags & FIXED_FLAGS)) {
        // as e2fsck has it: a device that was never to be changed, yet has more than its numbers
        for (int i = 4; i < EXT2_N_BLOCKS; i++) {
            if (in.block[i]) {
                if (fix("inode %u is a special file with block addresses and is cleared", (unsigned)ino))
                    clear_inode(ino, &in);
                return;
            }
        }
    }
    if ((in.flags & ~KNOWN_FLAGS) && fix("inode %u has marks that ext2 does not have", (unsigned)ino)) {
        in.flags &= KNOWN_FLAGS;
        changed = 1;
    }
    if (type >= EXT2_FT_CHR && (in.flags & FIXED_FLAGS) &&
        fix("inode %u is marked as not to be changed, which only a file or a directory can be", (unsigned)ino)) {
        in.flags &= ~FIXED_FLAGS;
        changed = 1;
    }
    if (in.dtime && fix("inode %u is in use and has a time of deletion", (unsigned)ino)) {
        in.dtime = 0;
        changed = 1;
    }
    if ((in.flags & EXT2_INDEX_FL) && (type != EXT2_FT_DIR || !(sb.feature_compat & EXT2_COMPAT_DIR_INDEX)) &&
        fix("inode %u is marked as a directory with an index of its names and cannot be one", (unsigned)ino)) {
        in.flags &= ~(uint32_t)EXT2_INDEX_FL;
        changed = 1;
    }
    // the index is not checked here, and a directory is as good without one
    if ((in.flags & EXT2_INDEX_FL) && drop_indexes &&
        fix("directory inode %u has an index of its names that may be out of date, and is left without", (unsigned)ino)) {
        in.flags &= ~(uint32_t)EXT2_INDEX_FL;
        changed = 1;
    }
    if (in.faddr && fix("inode %u has a fragment address, which nothing uses", (unsigned)ino)) {
        in.faddr = 0;
        changed = 1;
    }
    if (sb.creator_os != EXT2_OS_HURD && (in.osd2[0] | in.osd2[1] | in.osd2[2] | in.osd2[3]) &&
        fix("inode %u has the high halves of numbers that are whole in ext2", (unsigned)ino)) {
        memset(in.osd2, 0, 4);
        changed = 1;
    }

    if (in.file_acl) {
        if (claim_ea(in.file_acl)) {
            ea_blocks = 1;
        } else if (fix("inode %u has a block of extended attributes that is not one", (unsigned)ino)) {
            in.file_acl = 0;
            changed = 1;
        }
    }
    if (has_block_list(&in)) {
        w.is_dir = type == EXT2_FT_DIR;
        changed |= walk_blocks(&w, &in);
    }
    if (w.bad > BAD_BLOCKS_MAX) {
        if (fix("inode %u has too many bad block addresses and is cleared", (unsigned)ino))
            clear_inode(ino, &in);
        return;
    }

    if (type == EXT2_FT_DIR) {
        uint32_t size = (uint32_t)(w.last + 1) * block_size;

        if (w.last < 0) {
            if (fix("directory inode %u has no blocks and is cleared", (unsigned)ino))
                clear_inode(ino, &in);
            return;
        }
        if ((in.size != size || in.dir_acl) &&
            fix("directory inode %u has size %u and blocks for %u", (unsigned)ino, (unsigned)in.size, (unsigned)size)) {
            in.size = size;
            in.dir_acl = 0;
            changed = 1;
        }
    } else if (type != EXT2_FT_LNK) {
        uint64_t size = in.size | (uint64_t)in.dir_acl << 32, least = (uint64_t)(w.last < 0 ? 0 : w.last) * block_size;

        // a device or a pipe has no size
        if ((size < least || size > max_file_size || (size && type != EXT2_FT_REG)) &&
            fix("inode %u has size %llu, which its blocks do not go with", (unsigned)ino, (unsigned long long)size)) {
            size = (uint64_t)(w.last + 1) * block_size;
            in.size = (uint32_t)size;
            in.dir_acl = (uint32_t)(size >> 32);
            changed = 1;
        }
        if (type == EXT2_FT_REG && size >= 0x80000000u)
            large_files = 1;
    }
    sectors = (w.count + ea_blocks) * sectors_per_block;
    if (in.blocks != sectors &&
        fix("inode %u counts %u sectors and has %u", (unsigned)ino, (unsigned)in.blocks, (unsigned)sectors)) {
        in.blocks = sectors;
        changed = 1;
    }
    if (changed)
        put_inode(ino, &in);
    *state_at(ino) = type;
    if (type == EXT2_FT_DIR)
        dir_add(ino)->indexed = (in.flags & EXT2_INDEX_FL) != 0;
}

// Gives every inode but the first met with it a copy of each block claimed more than once.
static void copy_shared_blocks(void)
{
    sparse_new(&shared_first, sb.blocks_count / 8);
    // a block of extended attributes stays with the inodes it is that for
    for (uint32_t i = 0; i < ea_count; i++)
        set_sparse(&shared_first, eas[i].block);
    for (uint32_t ino = 1; ino <= sb.inodes_count; ino++) {
        struct walk w = { .ino = ino, .what = COPY };
        struct ext2_inode in;

        if (ino == EXT2_BAD_INO) {
            get_inode(ino, &in);
            bad_block_list(&in, COPY);
        } else if (state_of(ino)) {
            get_inode(ino, &in);
            if (has_block_list(&in) && walk_blocks(&w, &in))
                put_inode(ino, &in);
        }
    }
    for (uint32_t i = 0; i <= sb.blocks_count / 8 / PIECE; i++)
        free(shared_first.piece[i]);
    free(shared_first.piece);
    shared_first.piece = NULL;
}

static void pass1(void)
{
    check_resize();
    mark_records();
    for (uint32_t ino = 1; ino <= sb.inodes_count; ino++)
        check_inode(ino);
    if (shared_count)
        copy_shared_blocks();
}

// Pass 2.

static uint8_t entry_type(uint32_t ino)
{
    return (sb.feature_incompat & EXT2_INCOMPAT_FILETYPE) ? kind(ino) : EXT2_FT_UNKNOWN;
}

// Whether an entry at this place in a directory block can be gone past to the next one.
static int entry_ok(const struct ext2_dirent *de, unsigned room)
{
    return de->rec_len >= 12 && de->rec_len % 4 == 0 && de->rec_len <= room &&
           ext2_dirent_size(de->name_len) <= de->rec_len;
}

static int is_name(const struct ext2_dirent *de, const char *name)
{
    return de->name_len == strlen(name) && memcmp(de->name, name, de->name_len) == 0;
}

// Whether an earlier entry of the block has the same name; e2fsck looks no further than the
// block either.
static int name_repeats(const uint8_t *buf, const struct ext2_dirent *de)
{
    const struct ext2_dirent *e = (const struct ext2_dirent *)buf;

    for (; e != de; e = (const struct ext2_dirent *)((const uint8_t *)e + e->rec_len)) {
        if (e->inode && e->name_len == de->name_len && memcmp(e->name, de->name, de->name_len) == 0)
            return 1;
    }
    return 0;
}

static int check_dot(struct dir *d, struct ext2_dirent *de)
{
    int changed = 0, made = 0;

    if (!de->inode || !is_name(de, ".")) {
        if (!fix("directory inode %u does not begin with an entry for itself", (unsigned)d->ino))
            return 0;
        de->inode = d->ino;
        de->name_len = 1;
        memcpy(de->name, ".\0\0", 4);
        changed = made = 1;
    } else {
        if (de->inode != d->ino && fix("'.' in directory inode %u leads to inode %u", (unsigned)d->ino, (unsigned)de->inode)) {
            de->inode = d->ino;
            changed = 1;
        }
        // e2fsck wants a zero after the name
        if (de->name[1] && fix("'.' in directory inode %u has something after its name", (unsigned)d->ino)) {
            de->name[1] = 0;
            changed = 1;
        }
    }
    // the room after a '.' that was made here is where '..' has to go
    if (de->rec_len >= 24 && (made || (de->rec_len > 24 && fix("'.' in directory inode %u takes the room of other entries",
                                                               (unsigned)d->ino)))) {
        struct ext2_dirent *rest = (struct ext2_dirent *)((uint8_t *)de + 12);

        rest->inode = 0;
        rest->rec_len = (uint16_t)(de->rec_len - 12);
        rest->name_len = 0;
        rest->file_type = 0;
        de->rec_len = 12;
        changed = 1;
    }
    if (de->inode == d->ino && de->file_type != entry_type(d->ino) &&
        (made || fix("'.' in directory inode %u is marked as the wrong kind of file", (unsigned)d->ino))) {
        de->file_type = entry_type(d->ino);
        changed = 1;
    }
    return changed;
}

static int check_dotdot(struct dir *d, struct ext2_dirent *de)
{
    uint8_t type = (sb.feature_incompat & EXT2_INCOMPAT_FILETYPE) ? EXT2_FT_DIR : EXT2_FT_UNKNOWN;
    int changed = 0;

    if (!de->inode || !is_name(de, "..")) {
        if (!fix("directory inode %u has no entry for its parent after the one for itself", (unsigned)d->ino))
            return 0;
        // which directory it is to lead to is known only once every directory has been read
        de->inode = EXT2_ROOT_INO;
        de->name_len = 2;
        memcpy(de->name, "..\0", 4);
        de->file_type = type;
        d->dotdot = 0;
        return 1;
    }
    d->dotdot = de->inode;
    if (de->name[2] && fix("'..' in directory inode %u has something after its name", (unsigned)d->ino)) {
        de->name[2] = 0;
        changed = 1;
    }
    if (de->file_type != type && fix("'..' in directory inode %u is marked as the wrong kind of file", (unsigned)d->ino)) {
        de->file_type = type;
        changed = 1;
    }
    return changed;
}

static int check_entry(struct dir *d, const uint8_t *buf, struct ext2_dirent *de)
{
    const char *wrong = NULL;
    uint32_t ino = de->inode;
    struct dir *target;
    int changed = 0;

    if (ino > sb.inodes_count || (ino < first_ino && ino != EXT2_ROOT_INO))
        wrong = "leads to an inode number there is none of";
    else if (is_name(de, ".") || is_name(de, ".."))
        wrong = "is a second '.' or '..'";
    else if (ino == EXT2_ROOT_INO)
        wrong = "leads to the root directory";
    else if (!de->name_len)
        wrong = "has no name";
    else if (ino == d->ino)
        wrong = "leads to the directory it is in";
    else if (!state_of(ino))
        wrong = "leads to an inode that is not in use";
    else if (name_repeats(buf, de))
        wrong = "has the name of an entry before it";
    if (wrong) {
        if (!fix("an entry in directory inode %u for inode %u %s and is removed", (unsigned)d->ino, (unsigned)ino, wrong))
            return 0;
        de->inode = 0;
        return 1;
    }

    for (unsigned i = 0; i < de->name_len; i++) {
        if ((de->name[i] == '/' || de->name[i] == 0) &&
            fix("the name of an entry in directory inode %u has a character no name can have", (unsigned)d->ino)) {
            for (unsigned j = i; j < de->name_len; j++) {
                if (de->name[j] == '/' || de->name[j] == 0)
                    de->name[j] = '.';
            }
            changed = 1;
            break;
        }
    }
    if (de->file_type != entry_type(ino) &&
        fix("the entry '%.*s' in directory inode %u is marked as the wrong kind of file", (int)de->name_len, de->name,
            (unsigned)d->ino)) {
        de->file_type = entry_type(ino);
        changed = 1;
    }
    target = kind(ino) == EXT2_FT_DIR ? dir_find(ino) : NULL;
    if (target) {
        if (target->parent) {
            if (fix("the entry '%.*s' in directory inode %u is a second name for directory inode %u and is removed",
                    (int)de->name_len, de->name, (unsigned)d->ino, (unsigned)ino)) {
                de->inode = 0;
                return 1;
            }
        } else {
            target->parent = d->ino;
        }
    }
    count_link(ino);
    return changed;
}

static int check_dir_block(uint32_t index, uint64_t logical, uint8_t *buf)
{
    unsigned offset = 0, position = 0;
    struct ext2_dirent *before = NULL;
    int changed = 0;

    while (offset < block_size) {
        struct ext2_dirent *de = (struct ext2_dirent *)(buf + offset);
        unsigned room = block_size - offset;

        if (!entry_ok(de, room)) {
            if (!fix("directory inode %u has a damaged entry in its block %llu, from which on the block is emptied",
                     (unsigned)dirs[index].ino, (unsigned long long)logical))
                break;
            changed = 1;
            if (room < 12 && before) {
                before->rec_len = (uint16_t)(before->rec_len + room);
                break;
            }
            de->inode = 0;
            de->rec_len = (uint16_t)room;
            de->name_len = 0;
            de->file_type = 0;
        }
        if (logical == 0 && position == 0)
            changed |= check_dot(&dirs[index], de);
        else if (logical == 0 && position == 1)
            changed |= check_dotdot(&dirs[index], de);
        else if (de->inode)
            changed |= check_entry(&dirs[index], buf, de);
        before = de;
        offset += de->rec_len;
        position++;
    }
    return changed;
}

static void pass2(void)
{
    for (uint32_t i = 0; i < dir_count; i++) {
        struct ext2_inode in;
        uint64_t blocks;

        get_inode(dirs[i].ino, &in);
        blocks = in.size / block_size;
        for (uint64_t logical = 0; logical < blocks; logical++) {
            uint32_t block = bmap(&in, logical);

            if (!block)
                continue;
            rd(block, dbuf);
            if (check_dir_block(i, logical, dbuf)) {
                wr(block, dbuf);
                // an index of the names no longer describes a directory that was changed
                if (in.flags & EXT2_INDEX_FL) {
                    in.flags &= ~(uint32_t)EXT2_INDEX_FL;
                    put_inode(dirs[i].ino, &in);
                }
            }
        }
    }
}

// Pass 3.

// Finds an entry in a directory by name, or with no name by the inode it leads to, and gives
// the inode; with clear set, the entry is removed as well.
static uint32_t find_entry(uint32_t dir, const char *name, uint32_t ino, int clear)
{
    struct ext2_inode in;
    uint64_t blocks;

    get_inode(dir, &in);
    blocks = in.size / block_size;
    for (uint64_t logical = 0; logical < blocks; logical++) {
        uint32_t block = bmap(&in, logical);
        unsigned offset = 0, position = 0;

        if (!block)
            continue;
        rd(block, dbuf);
        while (offset < block_size) {
            struct ext2_dirent *de = (struct ext2_dirent *)(dbuf + offset);

            if (!entry_ok(de, block_size - offset))
                break;
            // the first two entries of a directory are its own
            if (de->inode && !(logical == 0 && position < 2) && (name ? is_name(de, name) : de->inode == ino)) {
                uint32_t got = de->inode;

                if (clear) {
                    de->inode = 0;
                    wr(block, dbuf);
                }
                return got;
            }
            offset += de->rec_len;
            position++;
        }
    }
    return 0;
}

static void fill_entry(struct ext2_dirent *de, const char *name, uint32_t ino, uint8_t type)
{
    de->inode = ino;
    de->name_len = (uint8_t)strlen(name);
    de->file_type = (sb.feature_incompat & EXT2_INCOMPAT_FILETYPE) ? type : EXT2_FT_UNKNOWN;
    memcpy(de->name, name, de->name_len);
}

// Puts a new entry in a directory, giving the directory another block if it has no room.
static int add_entry(uint32_t dir, const char *name, uint32_t ino, uint8_t type)
{
    unsigned need = ext2_dirent_size((unsigned)strlen(name));
    uint32_t fresh, *slot, *table = (uint32_t *)tables[0];
    struct ext2_inode in;
    uint64_t blocks;

    get_inode(dir, &in);
    blocks = in.size / block_size;
    for (uint64_t logical = 0; logical < blocks; logical++) {
        uint32_t block = bmap(&in, logical);
        unsigned offset = 0;

        if (!block)
            continue;
        rd(block, dbuf);
        while (offset < block_size) {
            struct ext2_dirent *de = (struct ext2_dirent *)(dbuf + offset);
            unsigned used = ext2_dirent_size(de->name_len);

            if (!entry_ok(de, block_size - offset))
                break;
            if (!de->inode && de->rec_len >= need) {
                fill_entry(de, name, ino, type);
            } else if (de->inode && de->rec_len >= used + need) {
                struct ext2_dirent *rest = (struct ext2_dirent *)((uint8_t *)de + used);

                rest->rec_len = (uint16_t)(de->rec_len - used);
                de->rec_len = (uint16_t)used;
                fill_entry(rest, name, ino, type);
            } else {
                offset += de->rec_len;
                continue;
            }
            wr(block, dbuf);
            goto added;
        }
    }

    if (blocks < EXT2_NDIR) {
        slot = &in.block[blocks];
    } else if (blocks < EXT2_NDIR + per_block_addresses) {
        if (!in.block[EXT2_IND]) {
            fresh = alloc_block(in.block[0]);
            if (!fresh)
                return -1;
            memset(table, 0, block_size);
            wr(fresh, table);
            in.block[EXT2_IND] = fresh;
            in.blocks += sectors_per_block;
            put_inode(dir, &in);
        }
        rd(in.block[EXT2_IND], table);
        slot = &table[blocks - EXT2_NDIR];
    } else {
        return -1;
    }
    fresh = alloc_block(in.block[0]);
    if (!fresh)
        return -1;
    memset(dbuf, 0, block_size);
    ((struct ext2_dirent *)dbuf)->rec_len = (uint16_t)block_size;
    fill_entry((struct ext2_dirent *)dbuf, name, ino, type);
    wr(fresh, dbuf);
    *slot = fresh;
    if (blocks >= EXT2_NDIR)
        wr(in.block[EXT2_IND], table);
    in.size += block_size;
    in.blocks += sectors_per_block;

added:
    in.flags &= ~(uint32_t)EXT2_INDEX_FL;
    in.mtime = in.ctime = now;
    put_inode(dir, &in);
    return 0;
}

// Makes an empty directory in an inode that is free, or in the one given, and returns its
// inode number or 0; the entry for it in its parent is the caller's to make.
static uint32_t make_dir(uint32_t ino, uint32_t parent, uint16_t permissions)
{
    struct ext2_dirent *de = (struct ext2_dirent *)dbuf;
    struct ext2_inode in;
    uint32_t block;
    struct dir *d;

    for (uint32_t i = first_ino; !ino && i <= sb.inodes_count; i++) {
        if (!state_of(i))
            ino = i;
    }
    if (!ino)
        return 0;
    block = alloc_block(gd[(ino - 1) / sb.inodes_per_group].inode_table);
    if (!block)
        return 0;
    *state_at(ino) = EXT2_FT_DIR;

    memset(dbuf, 0, block_size);
    de->rec_len = 12;
    fill_entry(de, ".", ino, EXT2_FT_DIR);
    de = (struct ext2_dirent *)(dbuf + 12);
    de->rec_len = (uint16_t)(block_size - 12);
    fill_entry(de, "..", parent, EXT2_FT_DIR);
    wr(block, dbuf);

    memset(&in, 0, sizeof in);
    in.mode = EXT2_S_IFDIR | permissions;
    in.size = block_size;
    in.atime = in.ctime = in.mtime = now;
    in.links_count = 2;
    in.blocks = sectors_per_block;
    in.block[0] = block;
    put_inode(ino, &in);

    d = dir_add(ino);
    d->dotdot = parent;
    return ino;
}

// Puts a file or directory that is in no directory into lost+found, under its inode number.
static int reconnect(uint32_t ino)
{
    char name[16];
    struct dir *d;

    snprintf(name, sizeof name, "#%u", (unsigned)ino);
    if (!lost_found_ino || add_entry(lost_found_ino, name, ino, kind(ino)) < 0) {
        printf("%s: inode %u could not be put in /lost+found\n", device, (unsigned)ino);
        left++;
        return -1;
    }
    count_link(ino);
    d = kind(ino) == EXT2_FT_DIR ? dir_find(ino) : NULL;
    if (d)
        d->parent = lost_found_ino;
    return 0;
}

static void find_lost_found(void)
{
    uint32_t ino = find_entry(EXT2_ROOT_INO, "lost+found", 0, 0);
    struct dir *d;

    if (ino && ino <= sb.inodes_count && kind(ino) == EXT2_FT_DIR) {
        lost_found_ino = ino;
        return;
    }
    // a file system is sound without one, so nothing is said when none can be made
    if (!writable)
        return;
    if (ino) {
        if (!fix("/lost+found is not a directory, and is taken out of the root to make room for one"))
            return;
        find_entry(EXT2_ROOT_INO, "lost+found", 0, 1);
        if (ino <= sb.inodes_count)
            uncount_link(ino);
    }
    if (!fix("there is no /lost+found"))
        return;
    ino = make_dir(0, EXT2_ROOT_INO, 0700);
    if (!ino || add_entry(EXT2_ROOT_INO, "lost+found", ino, EXT2_FT_DIR) < 0) {
        printf("%s: no room to make /lost+found\n", device);
        left++;
        // the directory that got no entry is taken back, with the block it was given
        if (ino) {
            *state_at(ino) = 0;
            recount = 1;
        }
        return;
    }
    d = dir_find(ino);
    d->parent = EXT2_ROOT_INO;
    d->links++;
    lost_found_ino = ino;
}

// Makes the second entry of a directory lead to its parent.
static void set_dotdot(uint32_t dir, uint32_t parent)
{
    struct ext2_inode in;
    struct ext2_dirent *de;
    uint32_t block;

    get_inode(dir, &in);
    block = bmap(&in, 0);
    if (!block)
        return;
    rd(block, dbuf);
    de = (struct ext2_dirent *)dbuf;
    if (!entry_ok(de, block_size) || de->rec_len + 12u > block_size)
        return;
    de = (struct ext2_dirent *)(dbuf + de->rec_len);
    if (!entry_ok(de, block_size - (unsigned)((uint8_t *)de - dbuf)) || !is_name(de, ".."))
        return;
    de->inode = parent;
    wr(block, dbuf);
}

static void pass3(void)
{
    struct ext2_inode in;
    struct dir *d;
    uint32_t stamp = 0;

    if (kind(EXT2_ROOT_INO) != EXT2_FT_DIR) {
        if (state_of(EXT2_ROOT_INO) && fix("the root inode is not a directory and is cleared")) {
            get_inode(EXT2_ROOT_INO, &in);
            clear_inode(EXT2_ROOT_INO, &in);
        }
        // with no root there is nothing to tell which directories and files can be reached
        if (state_of(EXT2_ROOT_INO) || !fix("there is no root directory, and an empty one is made")) {
            rootless = 1;
            return;
        }
        if (!make_dir(EXT2_ROOT_INO, EXT2_ROOT_INO, 0755)) {
            printf("%s: no room to make a root directory\n", device);
            left++;
            rootless = 1;
            return;
        }
    }
    dir_find(EXT2_ROOT_INO)->parent = EXT2_ROOT_INO;
    find_lost_found();

    for (uint32_t i = 0; i < dir_count; i++) {
        if (!dirs[i].parent && fix("directory inode %u is in no directory and goes to /lost+found", (unsigned)dirs[i].ino))
            reconnect(dirs[i].ino);
    }

    // Every directory must lead to the root through its parents; one that leads back to
    // itself is taken out of its parent and put in lost+found, which the rest then lead to.
    for (uint32_t i = 0; i < dir_count; i++) {
        stamp++;
        for (d = &dirs[i]; d && !d->done && d->ino != EXT2_ROOT_INO && d->parent; d = dir_find(d->parent)) {
            if (d->walk == stamp) {
                if (fix("directory inode %u is inside itself and goes to /lost+found", (unsigned)d->ino)) {
                    find_entry(d->parent, NULL, d->ino, 1);
                    uncount_link(d->ino);
                    d->parent = 0;
                    reconnect(d->ino);
                }
                break;
            }
            d->walk = stamp;
        }
        for (d = &dirs[i]; d && !d->done && d->ino != EXT2_ROOT_INO && d->parent; d = dir_find(d->parent))
            d->done = 1;
    }

    for (uint32_t i = 0; i < dir_count; i++) {
        d = &dirs[i];
        if (d->parent && d->dotdot != d->parent &&
            fix("'..' in directory inode %u leads to inode %u and its parent is inode %u", (unsigned)d->ino,
                (unsigned)d->dotdot, (unsigned)d->parent)) {
            set_dotdot(d->ino, d->parent);
            d->dotdot = d->parent;
        }
    }
    // a directory's own '.' is a name for it, and so is the '..' of each directory in it
    for (uint32_t i = 0; i < dir_count; i++) {
        struct dir *up = dirs[i].dotdot ? dir_find(dirs[i].dotdot) : NULL;

        dirs[i].links++;
        if (up)
            up->links++;
    }
}

// Pass 4.

static void pass4(void)
{
    for (uint32_t ino = EXT2_ROOT_INO; ino <= sb.inodes_count; ino++) {
        struct ext2_inode in;
        uint32_t links;

        if (!state_of(ino))
            continue;
        links = links_of(ino);
        get_inode(ino, &in);
        if (!links) {
            if (!in.size && !in.dir_acl) {
                if (fix("inode %u is empty and in no directory, and is cleared", (unsigned)ino))
                    clear_inode(ino, &in);
                continue;
            }
            if (!fix("inode %u is in no directory and goes to /lost+found", (unsigned)ino) || reconnect(ino) < 0)
                continue;
            links = links_of(ino);
            get_inode(ino, &in);
        }
        if (in.links_count != links &&
            fix("inode %u has %u names recorded and %u found", (unsigned)ino, (unsigned)in.links_count, (unsigned)links)) {
            in.links_count = (uint16_t)links;
            put_inode(ino, &in);
        }
    }
}

// Finds the blocks in use over again from the inodes left in use, after inodes whose blocks
// had been taken were cleared.
static void recount_blocks(void)
{
    memset(found, 0, (sb.blocks_count + 7) / 8);
    mark_records();
    for (uint32_t i = 0; i < ea_count; i++)
        eas[i].users = 0;
    for (uint32_t ino = 1; ino <= sb.inodes_count; ino++) {
        struct walk w = { .ino = ino, .what = RECOUNT };
        struct ext2_inode in;
        struct ea_block *e;

        if (ino == EXT2_BAD_INO) {
            get_inode(ino, &in);
            bad_block_list(&in, RECOUNT);
        } else if (state_of(ino)) {
            get_inode(ino, &in);
            e = in.file_acl ? ea_find(in.file_acl) : NULL;
            if (e) {
                e->users++;
                set_bit(found, e->block);
            }
            if (has_block_list(&in))
                walk_blocks(&w, &in);
        }
    }
}

// A block of extended attributes records how many inodes share it.
static void check_ea_counts(void)
{
    struct ext2_ea_header *h = (struct ext2_ea_header *)spare;

    for (uint32_t i = 0; i < ea_count; i++) {
        if (eas[i].users && eas[i].users != eas[i].recorded &&
            fix("extended attribute block %u is used by %u inodes and says %u", (unsigned)eas[i].block,
                (unsigned)eas[i].users, (unsigned)eas[i].recorded)) {
            rd(eas[i].block, spare);
            h->refcount = eas[i].users;
            wr(eas[i].block, spare);
        }
    }
}

// The indexes are not checked here, and in a file system that needed repairs they are not to
// be trusted, so every directory is left without one, which Linux reads as well.
static void drop_all_indexes(void)
{
    for (uint32_t i = 0; i < dir_count; i++) {
        struct ext2_inode in;

        if (!dirs[i].indexed || kind(dirs[i].ino) != EXT2_FT_DIR)
            continue;
        get_inode(dirs[i].ino, &in);
        if (in.flags & EXT2_INDEX_FL) {
            in.flags &= ~(uint32_t)EXT2_INDEX_FL;
            put_inode(dirs[i].ino, &in);
        }
    }
}

// Pass 5.

static void pass5(void)
{
    uint32_t free_blocks = 0, free_inodes = 0, bits = 8 * block_size;
    int maps = -1, counts = -1;

    for (uint32_t g = 0; g < group_count; g++) {
        uint32_t start = group_start(g), size = group_size(g), blocks_free = 0, inodes_free = 0, dirs_here = 0;

        memset(spare, 0, block_size);
        for (uint32_t i = 0; i < bits; i++) {
            // the bits past the end of a short last group are kept set
            if (i >= size || test_bit(found, start + i))
                set_bit(spare, i);
            else
                blocks_free++;
        }
        rd(gd[g].block_bitmap, dbuf);
        if (memcmp(spare, dbuf, block_size) != 0) {
            if (maps < 0)
                maps = fix("the maps of the blocks and inodes in use differ from what the files have");
            if (maps)
                wr(gd[g].block_bitmap, spare);
        }

        memset(spare, 0, block_size);
        for (uint32_t i = 0; i < bits; i++) {
            uint32_t ino = g * sb.inodes_per_group + i + 1;

            if (i >= sb.inodes_per_group || ino < first_ino || state_of(ino))
                set_bit(spare, i);
            else
                inodes_free++;
            if (i < sb.inodes_per_group && kind(ino) == EXT2_FT_DIR)
                dirs_here++;
        }
        rd(gd[g].inode_bitmap, dbuf);
        if (memcmp(spare, dbuf, block_size) != 0) {
            if (maps < 0)
                maps = fix("the maps of the blocks and inodes in use differ from what the files have");
            if (maps)
                wr(gd[g].inode_bitmap, spare);
        }

        if (gd[g].free_blocks_count != blocks_free || gd[g].free_inodes_count != inodes_free ||
            gd[g].used_dirs_count != dirs_here || (gd[g].flags & GROUP_UNINIT) || gd[g].itable_unused) {
            if (counts < 0)
                counts = fix("the counts of free blocks, free inodes and directories in the groups are wrong");
            if (counts) {
                gd[g].free_blocks_count = (uint16_t)blocks_free;
                gd[g].free_inodes_count = (uint16_t)inodes_free;
                gd[g].used_dirs_count = (uint16_t)dirs_here;
                gd[g].flags &= (uint16_t)~GROUP_UNINIT;
                gd[g].itable_unused = 0;
                gd_dirty = 1;
            }
        }
        free_blocks += blocks_free;
        free_inodes += inodes_free;
    }
    // The totals in the superblock are written only now and then, so they are out of date
    // after any power cut, and are brought up to date without a word as e2fsck does.
    if (counts != 0) {
        sb.free_blocks_count = free_blocks;
        sb.free_inodes_count = free_inodes;
    }
}

// What the superblock says besides the shape of the file system.
static void check_super(void)
{
    if (sb.r_blocks_count > sb.blocks_count / 2 &&
        fix("more than half of the blocks are kept back for the superuser, and none are from now on"))
        sb.r_blocks_count = 0;
    if (sb.last_orphan && fix("the superblock has a list of files to delete, which ext2 has none of"))
        sb.last_orphan = 0;
    if (large_files && (!(sb.feature_ro_compat & EXT2_RO_COMPAT_LARGE_FILE) || !sb.rev_level) &&
        fix("there are files of 2 GB or more and the file system is not marked as having any")) {
        if (!sb.rev_level) {
            sb.rev_level = 1;
            sb.first_ino = EXT2_OLD_FIRST_INO;
            sb.inode_size = EXT2_OLD_INODE_SIZE;
        }
        sb.feature_ro_compat |= EXT2_RO_COMPAT_LARGE_FILE;
    }
}

// The superblock and the group descriptors.

static int super_ok(const struct ext2_super *s)
{
    return s->magic == EXT2_MAGIC && s->log_block_size <= 2 && s->blocks_per_group && s->inodes_per_group;
}

static void read_super(uint32_t copy_at)
{
    static const uint32_t sizes[] = { 1024, 2048, 4096 };

    if (!copy_at) {
        read_at(EXT2_SUPER_OFFSET, &sb, sizeof sb);
        if (!super_ok(&sb))
            failed("no ext2 file system was found; if there was one, -b 8193 or -b 32768 may find a copy of its superblock");
        return;
    }
    // the copy is at a block number, and the size of a block is written in the copy
    for (unsigned i = 0; i < 3; i++) {
        if (pread(fd, &sb, sizeof sb, (off_t)copy_at * sizes[i]) == (ssize_t)sizeof sb && super_ok(&sb) &&
            (1024u << sb.log_block_size) == sizes[i]) {
            from_copy = 1;
            sb.block_group_nr = 0;
            return;
        }
    }
    failed("there is no copy of the superblock at block %u", (unsigned)copy_at);
}

// Whether each group's maps and inodes are in the group, clear of each other and of the copies
// of the superblock and descriptors that some groups begin with.
static int descriptors_ok(const struct ext2_group *d)
{
    for (uint32_t g = 0; g < group_count; g++) {
        uint32_t start = group_start(g), end = start + group_size(g);
        uint32_t first = start + (ext2_group_has_super(&sb, g) ? 1 + gdt_blocks + reserved_gdt : 0);
        uint32_t blocks = d[g].block_bitmap, inodes = d[g].inode_bitmap, table = d[g].inode_table;

        if (blocks < first || blocks >= end || inodes < first || inodes >= end || table < first ||
            table + table_blocks > end || blocks == inodes || (blocks >= table && blocks < table + table_blocks) ||
            (inodes >= table && inodes < table + table_blocks))
            return 0;
    }
    return 1;
}

// Reads the superblock and group descriptors and refuses what this program does not know.
static void open_fs(uint32_t copy_at)
{
    off_t length = lseek(fd, 0, SEEK_END);
    size_t bytes;
    uint64_t n;

    if (length < EXT2_SUPER_OFFSET + EXT2_SUPER_SIZE)
        failed("too small to hold a file system");
    read_super(copy_at);
    block_size = 1024u << sb.log_block_size;
    per_block_addresses = block_size / 4;
    sectors_per_block = block_size / 512;
    first_ino = sb.rev_level ? sb.first_ino : EXT2_OLD_FIRST_INO;
    inode_size = sb.rev_level ? sb.inode_size : EXT2_OLD_INODE_SIZE;
    n = per_block_addresses;
    max_file_size = (EXT2_NDIR + n + n * n + n * n * n) * block_size;

    if (sb.feature_compat & EXT2_COMPAT_HAS_JOURNAL)
        failed("has a journal (ext3 or ext4), which this program does not check");
    if (sb.feature_incompat & ~(uint32_t)EXT2_INCOMPAT_FILETYPE)
        failed("has features this program does not know (incompat %#x)", (unsigned)sb.feature_incompat);
    if (sb.feature_ro_compat & ~(uint32_t)(EXT2_RO_COMPAT_SPARSE | EXT2_RO_COMPAT_LARGE_FILE))
        failed("has features this program does not know (ro_compat %#x)", (unsigned)sb.feature_ro_compat);
    if (inode_size < EXT2_OLD_INODE_SIZE || inode_size > block_size || (inode_size & (inode_size - 1)) ||
        first_ino < EXT2_OLD_FIRST_INO || sb.blocks_per_group > 8 * block_size ||
        sb.inodes_per_group > 8 * block_size || sb.first_data_block != (block_size == 1024 ? 1u : 0u) ||
        sb.blocks_count <= sb.first_data_block)
        failed("the superblock makes no sense; -b 8193 or -b 32768 may find a copy that does");
    if ((uint64_t)sb.blocks_count * block_size > (uint64_t)length)
        failed("the file system is %u blocks of %u bytes, which is more than the device holds", (unsigned)sb.blocks_count,
               (unsigned)block_size);

    inodes_per_block = block_size / inode_size;
    table_blocks = (sb.inodes_per_group + inodes_per_block - 1) / inodes_per_block;
    group_count = (sb.blocks_count - sb.first_data_block + sb.blocks_per_group - 1) / sb.blocks_per_group;
    gdt_blocks = (group_count * (uint32_t)sizeof *gd + block_size - 1) / block_size;
    reserved_gdt = (sb.feature_compat & EXT2_COMPAT_RESIZE_INODE) ? sb.reserved_gdt_blocks : 0;
    if (first_ino > sb.inodes_per_group * group_count)
        failed("the superblock makes no sense; -b 8193 or -b 32768 may find a copy that does");
    bytes = (size_t)gdt_blocks * block_size;

    gd = get_memory(bytes);
    read_at((uint64_t)((copy_at ? copy_at : sb.first_data_block) + 1) * block_size, gd, bytes);
    if (!copy_at && group_count > 1) {
        struct ext2_group *copy = get_memory(bytes);
        int differ = 0;

        read_at((uint64_t)(group_start(1) + 1) * block_size, copy, bytes);
        for (uint32_t g = 0; g < group_count; g++)
            differ |= gd[g].block_bitmap != copy[g].block_bitmap || gd[g].inode_bitmap != copy[g].inode_bitmap ||
                      gd[g].inode_table != copy[g].inode_table;
        // Where the maps and inodes are is written when a file system is made and never
        // again, and the first descriptors are rewritten all the time, so the copy is the
        // one to believe; the counts it has are old, and are made anew at the end.
        if (differ && descriptors_ok(copy)) {
            from_copy = fix("the group descriptors do not say what their copy says of where the maps and inodes are, "
                            "and the copy is believed");
            memcpy(gd, copy, bytes);
        }
        free(copy);
    }
    if (!descriptors_ok(gd))
        failed("the group descriptors are damaged%s", copy_at ? "" : "; -b 8193 or -b 32768 may find a copy that is not");
}

static void usage(void)
{
    fprintf(stderr, "usage: fsck.ext2 [-p|-y|-n] [-f] [-b superblock] device\n");
    exit(EXIT_USAGE);
}

int main(int argc, char **argv)
{
    uint32_t copy_at = 0;
    int force = 0, opt;
    char *end;

    while ((opt = getopt(argc, argv, "apynfb:")) != -1) {
        switch (opt) {
        // what fsck's wrappers on other systems give for -p
        case 'a':
        case 'p':
            preen = 1;
            answer = YES;
            break;
        case 'y':
            answer = YES;
            break;
        case 'n':
            answer = NO;
            break;
        case 'f':
            force = 1;
            break;
        case 'b':
            copy_at = (uint32_t)strtoul(optarg, &end, 10);
            if (*end || !copy_at)
                usage();
            break;
        default:
            usage();
        }
    }
    if (argc - optind != 1)
        usage();
    device = argv[optind];
    // with nobody to ask, nothing is changed
    if (answer == ASK && !isatty(0))
        answer = NO;

    writable = answer != NO;
    fd = open(device, writable ? O_RDWR : O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "fsck.ext2: %s: %s%s\n", device, strerror(errno),
                errno == EBUSY ? " (it is mounted, and can be looked at with -n)" : "");
        exit(EXIT_FAILED);
    }
    now = (uint32_t)time(NULL);
    open_fs(copy_at);

    if (!force && !from_copy && (sb.state & EXT2_STATE_VALID) && !(sb.state & EXT2_STATE_ERROR)) {
        printf("%s: clean, %u/%u files, %u/%u blocks\n", device, (unsigned)(sb.inodes_count - sb.free_inodes_count),
               (unsigned)sb.inodes_count, (unsigned)(sb.blocks_count - sb.free_blocks_count), (unsigned)sb.blocks_count);
        return 0;
    }
    if (copy_at) {
        printf("%s: the copy of the superblock at block %u takes the place of the first\n", device, (unsigned)copy_at);
        if (writable)
            fixed++;
        else
            left++;
    }
    if (!(sb.state & EXT2_STATE_VALID)) {
        // whatever had it mounted may have been changing directories when it stopped
        drop_indexes = 1;
        if (!preen)
            printf("%s: was not unmounted cleanly\n", device);
    }
    if (sb.inodes_count != sb.inodes_per_group * group_count &&
        fix("the superblock counts %u inodes and the groups have %u", (unsigned)sb.inodes_count,
            (unsigned)(sb.inodes_per_group * group_count)))
        sb.inodes_count = sb.inodes_per_group * group_count;
    if (sb.inodes_count != sb.inodes_per_group * group_count)
        failed("the count of inodes cannot be left wrong");

    need_kb = (sb.blocks_count / 8 + sb.inodes_count + 9 * block_size + gdt_blocks * block_size) / 1024 + 16;
    found = get_memory((sb.blocks_count + 7) / 8);
    sparse_new(&istate, sb.inodes_count);
    itable = get_memory(block_size);
    // a damaged entry at the very end of a directory block is looked at a little past the end
    dbuf = get_memory(block_size + 8);
    spare = get_memory(block_size);
    for (int i = 0; i < 3; i++) {
        tables[i] = get_memory(block_size);
        map_buf[i] = get_memory(block_size);
    }

    pass1();
    pass2();
    pass3();
    if (!rootless)
        pass4();
    if (recount)
        recount_blocks();
    check_ea_counts();
    pass5();
    check_super();
    if (fixed)
        drop_all_indexes();
    flush_inodes();

    if (gd_dirty || from_copy)
        write_at((uint64_t)(sb.first_data_block + 1) * block_size, gd, (size_t)gdt_blocks * block_size);
    if (left) {
        sb.state |= EXT2_STATE_ERROR;
    } else {
        sb.state |= EXT2_STATE_VALID;
        sb.state &= (uint16_t)~EXT2_STATE_ERROR;
    }
    sb.lastcheck = sb.wtime = now;
    sb.mnt_count = 0;
    write_at(EXT2_SUPER_OFFSET, &sb, sizeof sb);
    if (writable && fsync(fd) < 0 && errno != EINVAL && errno != ENOSYS)
        failed("%s", strerror(errno));
    close(fd);

    printf("%s: %u/%u files, %u/%u blocks", device, (unsigned)(sb.inodes_count - sb.free_inodes_count),
           (unsigned)sb.inodes_count, (unsigned)(sb.blocks_count - sb.free_blocks_count), (unsigned)sb.blocks_count);
    if (fixed)
        printf(", %u problem%s put right", fixed, fixed == 1 ? "" : "s");
    if (left)
        printf(", %u problem%s left", left, left == 1 ? "" : "s");
    printf("\n");
    return left ? EXIT_LEFT : fixed ? EXIT_FIXED : 0;
}
