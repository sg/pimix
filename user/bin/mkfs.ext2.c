// mkfs.ext2: makes an empty ext2 file system on a block device, or in a file that is to be
// used as one. Started as mkfs.ext4 it makes an ext4 one.
//
//   mkfs.ext2 [-b BLOCKSIZE] [-i BYTES_PER_INODE] [-L LABEL] [-q] DEVICE [BLOCKS]
//
// The file system is one that Linux and e2fsprogs take as their own: revision 1 with
// 128-byte inodes and the filetype, sparse_super and large_file features; or, of ext4, inodes of
// 256 bytes, extents, a journal, and checksums of all records. Nothing of it is
// held in memory but the group descriptors and one group's bitmaps, so a card of any size is
// made in the memory every program gets.

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "core/crc.h"
#include "ext2.h"
#include "fs/journal_disk.h"

// lost+found is made with room for a few hundred names, so that fsck seldom has to find it
// more when it has files to put there
#define LOST_FOUND_BYTES 16384u
// a last group with less than its own records and this much besides is left off
#define SMALLEST_REMAINDER 50u
// fsck.ext2 keeps a byte for every inode in memory, of which there is little, so a large card
// is not given all the inodes its size would allow
#define MOST_INODES 262144u
#define ZERO_CHUNK 16384u
// what the fields of ext4's larger inodes take that Linux and Pimix know
#define EXTRA_SIZE 32u
// The journal's blocks, by the size of the file system as mke2fs has it, but no more than the second:
// Pimix empties it long before, and a card has better uses for 100 MB.
#define JOURNAL_SMALL 1024u
#define JOURNAL_LARGE 4096u

static const char *program = "mkfs.ext2", *device;
static int fd, ext4;
static uint32_t inode_size = EXT2_OLD_INODE_SIZE, journal_blocks, csum_seed;
static uint32_t block_size, blocks, first_data, per_group, groups, inodes_per_group, table_blocks, gdt_blocks;
static struct ext2_super sb;
static struct ext2_group *descriptors;
static uint8_t *block, *zeros;

static void fail(const char *fmt, ...)
{
    va_list ap;

    fprintf(stderr, "%s: ", program);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static void usage(void)
{
    fprintf(stderr, "usage: %s [-b blocksize] [-i bytes-per-inode] [-L label] [-q] device [blocks]\n", program);
    exit(2);
}

static void write_at(uint64_t offset, const void *buf, size_t n)
{
    const char *p = buf;

    while (n) {
        ssize_t put = pwrite(fd, p, n, (off_t)offset);

        if (put <= 0)
            fail("%s: write: %s", device, put < 0 ? strerror(errno) : "no room");
        p += put;
        offset += (uint64_t)put;
        n -= (size_t)put;
    }
}

static void write_block(uint32_t number, const void *buf)
{
    write_at((uint64_t)number * block_size, buf, block_size);
}

static void set_bits(uint8_t *map, uint32_t from, uint32_t to)
{
    for (uint32_t bit = from; bit < to; bit++)
        map[bit / 8] |= (uint8_t)(1u << (bit % 8));
}

static uint32_t group_start(uint32_t group)
{
    return first_data + group * per_group;
}

static uint32_t group_size(uint32_t group)
{
    uint32_t left = blocks - group_start(group);

    return left < per_group ? left : per_group;
}

// The blocks at the start of a group that hold the file system's own records.
static uint32_t group_overhead(uint32_t group)
{
    return (ext2_group_has_super(&sb, group) ? 1 + gdt_blocks : 0) + 2 + table_blocks;
}

// Settles how many groups there are and how many inodes each has; a last group too short to
// be of use is left off, which can change the room the group descriptors take.
static void lay_out(uint64_t bytes_per_inode, int capped)
{
    uint32_t per_block = block_size / inode_size;

    per_group = 8 * block_size;
    for (;;) {
        if (blocks <= first_data + SMALLEST_REMAINDER)
            fail("%s: too small for a file system", device);
        groups = (blocks - first_data + per_group - 1) / per_group;
        gdt_blocks = (groups * (uint32_t)sizeof(struct ext2_group) + block_size - 1) / block_size;

        uint64_t wanted = (uint64_t)blocks * block_size / bytes_per_inode;
        if (wanted < 2 * EXT2_OLD_FIRST_INO)
            wanted = 2 * EXT2_OLD_FIRST_INO;
        if (capped && wanted > MOST_INODES)
            wanted = MOST_INODES;
        uint64_t each = (wanted + groups - 1) / groups;
        // whole blocks of the inode table and bytes of the bitmap, and no more inodes than that has bits
        uint32_t unit = per_block < 8 ? 8 : per_block;
        each = (each + unit - 1) / unit * unit;
        if (each > per_group)
            each = per_group;
        inodes_per_group = (uint32_t)each;
        table_blocks = inodes_per_group / per_block;

        uint32_t last = groups - 1;
        if (group_size(last) >= group_overhead(last) + SMALLEST_REMAINDER)
            break;
        blocks = group_start(last);
    }
}

static void fill_uuid(uint8_t *uuid)
{
    int source = open("/dev/urandom", O_RDONLY);
    ssize_t got = source < 0 ? 0 : read(source, uuid, 16);

    if (source >= 0)
        close(source);
    if (got != 16) {
        // with no source of random numbers the time is what tells one run from another
        struct timespec now = { 0, 0 };
        uint64_t state;

        clock_gettime(CLOCK_REALTIME, &now);
        state = (uint64_t)now.tv_sec * 1000000007u ^ (uint64_t)now.tv_nsec << 20 ^ (uint64_t)getpid() << 48 ^ blocks;
        for (int i = 0; i < 16; i++) {
            state = state * 6364136223846793005u + 1442695040888963407u;
            uuid[i] = (uint8_t)(state >> 56);
        }
    }
    // the marks of a random UUID
    uuid[6] = (uint8_t)((uuid[6] & 0x0f) | 0x40);
    uuid[8] = (uint8_t)((uuid[8] & 0x3f) | 0x80);
}

static struct ext2_dirent *entry(uint8_t *at, uint32_t inode, uint16_t rec_len, const char *name)
{
    struct ext2_dirent *de = (struct ext2_dirent *)at;

    de->inode = inode;
    de->rec_len = rec_len;
    de->name_len = (uint8_t)strlen(name);
    de->file_type = inode ? EXT2_FT_DIR : EXT2_FT_UNKNOWN;
    memcpy(de->name, name, de->name_len);
    return de;
}

// Has `count` blocks from `start` be the whole of a file.
static void give_blocks(struct ext2_inode *in, uint32_t start, uint32_t count)
{
    in->size = count * block_size;
    in->blocks = count * (block_size / 512);
    if (ext4) {
        struct ext4_extent_head head = { .magic = EXT4_EXTENT_MAGIC, .entries = 1, .max = 4 };
        struct ext4_extent extent = { .len = (uint16_t)count, .start = start };

        in->flags = EXT4_EXTENTS_FL;
        memcpy(in->block, &head, sizeof head);
        memcpy((uint8_t *)in->block + sizeof head, &extent, sizeof extent);
        return;
    }
    for (uint32_t i = 0; i < count; i++)
        in->block[i] = start + i;
}

static struct ext2_inode *inode_in(uint8_t *table, uint32_t ino)
{
    return (struct ext2_inode *)(table + (ino - 1) * inode_size);
}

// Gives an inode its times and, of ext4, what follows its first 128 bytes, with its checksum.
static void finish_inode(uint8_t *table, uint32_t ino, uint32_t now)
{
    struct ext2_inode *in = inode_in(table, ino);
    uint16_t *more = (uint16_t *)(in + 1);
    uint32_t crc, generation = in->generation;

    in->atime = in->ctime = in->mtime = now;
    if (!ext4)
        return;
    more[0] = EXTRA_SIZE;
    // when it was made, after the parts of the other times that do not fit above
    memcpy(more + 8, &now, sizeof now);
    // with zeros where it goes
    crc = crc32c(crc32c(crc32c(csum_seed, &ino, sizeof ino), &generation, sizeof generation), in, inode_size);
    in->checksum_low = (uint16_t)crc;
    more[1] = (uint16_t)(crc >> 16);
}

// Writes a block of a directory, of which `last` is the last entry; it is given the rest of the block but
// for what ext4 keeps the checksum in.
static void write_names(uint32_t number, uint32_t ino, struct ext2_dirent *last)
{
    uint32_t end = block_size, generation = 0;

    if (ext4) {
        struct ext2_dirent *tail;
        uint32_t crc;

        end -= 12;
        last->rec_len = (uint16_t)(end - (uint32_t)((uint8_t *)last - block));
        tail = (struct ext2_dirent *)(block + end);
        tail->rec_len = 12;
        tail->file_type = EXT4_FT_CHECKSUM;
        crc = crc32c(crc32c(crc32c(csum_seed, &ino, sizeof ino), &generation, sizeof generation), block, end);
        memcpy(tail->name, &crc, sizeof crc);
    } else {
        last->rec_len = (uint16_t)(end - (uint32_t)((uint8_t *)last - block));
    }
    write_block(number, block);
}

static void clear_blocks(uint32_t start, uint32_t count)
{
    uint64_t at = (uint64_t)start * block_size, left = (uint64_t)count * block_size;

    while (left) {
        size_t part = left < ZERO_CHUNK ? (size_t)left : ZERO_CHUNK;

        write_at(at, zeros, part);
        at += part;
        left -= part;
    }
}

// Writes a journal with nothing in it. An earlier one in the same place would have transactions with the
// numbers that this one comes to, which after a loss of power would pass for damaged ones of it.
static void write_journal(uint32_t number)
{
    clear_blocks(number + 1, journal_blocks - 1);
    memset(block, 0, block_size);
    put32(block, JOURNAL_MAGIC);
    put32(block + 4, SUPER_V2);
    put32(block + SUPER_BLOCK_SIZE, block_size);
    put32(block + SUPER_MAXLEN, journal_blocks);
    put32(block + SUPER_FIRST, 1);
    put32(block + SUPER_SEQUENCE, 1);
    memcpy(block + SUPER_UUID, sb.uuid, sizeof sb.uuid);
    put32(block + SUPER_USERS, 1);
    write_block(number, block);
}

// Of a group's bitmap, the lower half, which is all that descriptors of 32 bytes have room for.
static uint16_t bitmap_sum(uint32_t bits)
{
    return ext4 ? (uint16_t)crc32c(csum_seed, block, bits / 8) : 0;
}

static void super_sum(void)
{
    if (ext4)
        sb.checksum = crc32c(~0u, &sb, offsetof(struct ext2_super, checksum));
}

int main(int argc, char **argv)
{
    uint64_t bytes_per_inode = 0, size, given = 0;
    const char *label = "";
    int quiet = 0, opt, chose_block_size = 0;
    char *end, *slash = strrchr(argv[0], '/');

    if (!strcmp(slash ? slash + 1 : argv[0], "mkfs.ext4")) {
        program = "mkfs.ext4";
        ext4 = 1;
        inode_size = 256;
    }
    while ((opt = getopt(argc, argv, "b:i:L:q")) != -1) {
        switch (opt) {
        case 'b':
            block_size = (uint32_t)strtoul(optarg, &end, 10);
            if (*end || (block_size != 1024 && block_size != 2048 && block_size != 4096))
                fail("the block size must be 1024, 2048 or 4096");
            chose_block_size = 1;
            break;
        case 'i':
            bytes_per_inode = strtoull(optarg, &end, 10);
            if (*end || bytes_per_inode < 1024 || bytes_per_inode > 64 * 1024 * 1024)
                fail("the bytes for each inode must be from 1024 to 67108864");
            break;
        case 'L':
            label = optarg;
            if (strlen(label) > sizeof sb.volume_name)
                fail("the label can have no more than %u characters", (unsigned)sizeof sb.volume_name);
            break;
        case 'q':
            quiet = 1;
            break;
        default:
            usage();
        }
    }
    if (argc - optind < 1 || argc - optind > 2)
        usage();
    device = argv[optind];
    if (argc - optind == 2) {
        given = strtoull(argv[optind + 1], &end, 10);
        if (*end || !given)
            usage();
    }

    fd = open(device, O_RDWR);
    if (fd < 0)
        fail("%s: %s%s", device, strerror(errno), errno == EBUSY ? " (it is mounted)" : "");
    off_t length = lseek(fd, 0, SEEK_END);
    if (length < 0)
        fail("%s: its size cannot be found: %s", device, strerror(errno));
    size = (uint64_t)length;
    if (given) {
        // as mke2fs has it: a count of blocks if their size was given, and of kilobytes if not
        uint64_t asked = given * (chose_block_size ? block_size : 1024);

        if (asked > size)
            fail("%s: has only %llu bytes", device, (unsigned long long)size);
        size = asked;
    }
    if (!block_size)
        block_size = size < 512ull * 1024 * 1024 ? 1024 : 4096;
    int capped = !bytes_per_inode;
    if (!bytes_per_inode)
        bytes_per_inode = size < 3ull * 1024 * 1024 ? 8192 : size < 512ull * 1024 * 1024 ? 4096 : 16384;
    if (bytes_per_inode < block_size)
        bytes_per_inode = block_size;
    if (size / block_size > UINT32_MAX)
        fail("%s: too large for %s with blocks of %u bytes", device, ext4 ? "ext4" : "ext2", (unsigned)block_size);
    blocks = (uint32_t)(size / block_size);
    first_data = block_size == 1024 ? 1 : 0;

    sb.feature_incompat = EXT2_INCOMPAT_FILETYPE;
    sb.feature_ro_compat = EXT2_RO_COMPAT_SPARSE | EXT2_RO_COMPAT_LARGE_FILE;
    if (ext4) {
        sb.feature_compat = EXT2_COMPAT_HAS_JOURNAL | EXT2_COMPAT_EXT_ATTR;
        sb.feature_incompat |= EXT4_INCOMPAT_EXTENTS;
        sb.feature_ro_compat |= EXT4_RO_COMPAT_HUGE_FILE | EXT4_RO_COMPAT_DIR_NLINK | EXT4_RO_COMPAT_EXTRA_SIZE |
                                EXT4_RO_COMPAT_META_CSUM;
    }
    lay_out(bytes_per_inode, capped);
    if (ext4)
        journal_blocks = blocks < 32768 ? JOURNAL_SMALL : JOURNAL_LARGE;

    uint32_t now = (uint32_t)time(NULL);
    uint32_t lost_blocks = LOST_FOUND_BYTES / block_size;
    if (lost_blocks > EXT2_NDIR)
        lost_blocks = EXT2_NDIR;
    uint32_t root_block = group_start(0) + group_overhead(0), lost_block = root_block + 1;
    uint32_t journal_block = lost_block + lost_blocks;
    // the root directory, lost+found and the journal, after the first group's records
    uint32_t files_blocks = 1 + lost_blocks + journal_blocks;
    if (ext4 && group_size(0) < group_overhead(0) + files_blocks + SMALLEST_REMAINDER)
        fail("%s: too small for ext4's journal; mkfs.ext2 needs less", device);
    if (group_size(0) < group_overhead(0) + files_blocks + 1)
        fail("%s: too small for a file system", device);

    descriptors = calloc(gdt_blocks, block_size);
    block = malloc(block_size);
    zeros = calloc(1, ZERO_CHUNK);
    if (!descriptors || !block || !zeros)
        fail("out of memory");

    uint32_t free_blocks = 0, free_inodes = 0;
    for (uint32_t g = 0; g < groups; g++) {
        uint32_t at = group_start(g) + (ext2_group_has_super(&sb, g) ? 1 + gdt_blocks : 0);
        uint32_t used = group_overhead(g) + (g == 0 ? files_blocks : 0);

        descriptors[g].block_bitmap = at;
        descriptors[g].inode_bitmap = at + 1;
        descriptors[g].inode_table = at + 2;
        descriptors[g].free_blocks_count = (uint16_t)(group_size(g) - used);
        descriptors[g].free_inodes_count = (uint16_t)(inodes_per_group - (g == 0 ? EXT2_OLD_FIRST_INO : 0));
        descriptors[g].used_dirs_count = g == 0 ? 2 : 0;
        free_blocks += descriptors[g].free_blocks_count;
        free_inodes += descriptors[g].free_inodes_count;
    }

    sb.inodes_count = inodes_per_group * groups;
    sb.blocks_count = blocks;
    sb.free_blocks_count = free_blocks;
    sb.free_inodes_count = free_inodes;
    sb.first_data_block = first_data;
    sb.log_block_size = block_size == 1024 ? 0 : block_size == 2048 ? 1 : 2;
    sb.log_frag_size = sb.log_block_size;
    sb.blocks_per_group = per_group;
    sb.frags_per_group = per_group;
    sb.inodes_per_group = inodes_per_group;
    sb.wtime = sb.mkfs_time = now;
    // no check is forced after some number of mounts
    sb.max_mnt_count = 0xffff;
    sb.magic = EXT2_MAGIC;
    sb.state = EXT2_STATE_VALID;
    // what to do on finding the file system damaged: carry on
    sb.errors = 1;
    sb.lastcheck = now;
    sb.rev_level = 1;
    sb.first_ino = EXT2_OLD_FIRST_INO;
    sb.inode_size = (uint16_t)inode_size;
    fill_uuid(sb.uuid);
    memcpy(sb.volume_name, label, strlen(label));

    uint32_t table_bytes = (EXT2_OLD_FIRST_INO * inode_size + block_size - 1) / block_size * block_size;
    uint8_t *table = calloc(1, table_bytes);
    if (!table)
        fail("out of memory");
    struct ext2_inode *root = inode_in(table, EXT2_ROOT_INO), *lost = inode_in(table, EXT2_OLD_FIRST_INO);
    root->mode = EXT2_S_IFDIR | 0755;
    root->links_count = 3;
    give_blocks(root, root_block, 1);
    lost->mode = EXT2_S_IFDIR | 0700;
    lost->links_count = 2;
    give_blocks(lost, lost_block, lost_blocks);
    if (ext4) {
        struct ext2_inode *journal = inode_in(table, EXT2_JOURNAL_INO);

        csum_seed = crc32c(~0u, sb.uuid, sizeof sb.uuid);
        journal->mode = EXT2_S_IFREG | 0600;
        journal->links_count = 1;
        give_blocks(journal, journal_block, journal_blocks);
        sb.journal_inum = EXT2_JOURNAL_INO;
        // where e2fsck finds the journal if its inode is lost
        sb.journal_backup_type = 1;
        memcpy(sb.journal_blocks, journal->block, sizeof journal->block);
        sb.journal_blocks[16] = journal->size;
        sb.checksum_type = 1;
        sb.min_extra_isize = sb.want_extra_isize = EXTRA_SIZE;
    }

    if (!quiet)
        printf("%s: %u blocks of %u bytes in %u group%s, %u inodes\n", device, (unsigned)blocks, (unsigned)block_size,
               (unsigned)groups, groups == 1 ? "" : "s", (unsigned)sb.inodes_count);

    // Whatever was at the start before, a boot sector or another file system's first block,
    // must not be taken for what the device now holds; the superblock itself is written last,
    // so that a run that is cut short leaves nothing that passes for a file system.
    write_at(0, zeros, EXT2_SUPER_OFFSET + EXT2_SUPER_SIZE);

    for (uint32_t g = 0; g < groups; g++) {
        uint32_t used = group_overhead(g) + (g == 0 ? files_blocks : 0);

        memset(block, 0, block_size);
        set_bits(block, 0, used);
        // the bits past the end of a short last group stand for blocks that are not there
        set_bits(block, group_size(g), 8 * block_size);
        write_block(descriptors[g].block_bitmap, block);
        descriptors[g].block_bitmap_csum = bitmap_sum(per_group);

        memset(block, 0, block_size);
        if (g == 0)
            set_bits(block, 0, EXT2_OLD_FIRST_INO);
        set_bits(block, inodes_per_group, 8 * block_size);
        write_block(descriptors[g].inode_bitmap, block);
        descriptors[g].inode_bitmap_csum = bitmap_sum(inodes_per_group);

        if (ext4) {
            struct ext2_group *d = &descriptors[g];
            uint32_t crc;

            d->flags = g ? EXT4_BG_INODE_UNINIT : 0;
            d->itable_unused = d->free_inodes_count;
            // with zeros where it goes, which are the last two bytes
            crc = crc32c(crc32c(csum_seed, &g, sizeof g), d, sizeof *d);
            d->checksum = (uint16_t)crc;
        }
    }

    for (uint32_t g = 0; g < groups; g++) {
        uint32_t start = group_start(g);

        if (ext2_group_has_super(&sb, g)) {
            if (g > 0) {
                memset(block, 0, block_size);
                sb.block_group_nr = (uint16_t)g;
                super_sum();
                memcpy(block, &sb, block_size < sizeof sb ? block_size : sizeof sb);
                write_block(start, block);
            }
            for (uint32_t i = 0; i < gdt_blocks; i++)
                write_block(start + 1 + i, (uint8_t *)descriptors + (size_t)i * block_size);
        }

        // ext4's descriptors say which inodes were never used, and nothing reads those
        if (!ext4)
            clear_blocks(descriptors[g].inode_table, table_blocks);
        if (!quiet && groups > 8 && isatty(1)) {
            printf("\rgroup %u of %u", (unsigned)(g + 1), (unsigned)groups);
            fflush(stdout);
        }
    }
    if (!quiet && groups > 8 && isatty(1))
        printf("\n");

    // the root directory, and lost+found in it
    finish_inode(table, EXT2_ROOT_INO, now);
    finish_inode(table, EXT2_OLD_FIRST_INO, now);
    if (ext4) {
        finish_inode(table, EXT2_JOURNAL_INO, now);
        write_journal(journal_block);
    }
    write_at((uint64_t)descriptors[0].inode_table * block_size, table, table_bytes);
    free(table);

    memset(block, 0, block_size);
    entry(block, EXT2_ROOT_INO, 12, ".");
    entry(block + 12, EXT2_ROOT_INO, 12, "..");
    write_names(root_block, EXT2_ROOT_INO, entry(block + 24, EXT2_OLD_FIRST_INO, 0, "lost+found"));
    memset(block, 0, block_size);
    entry(block, EXT2_OLD_FIRST_INO, 12, ".");
    write_names(lost_block, EXT2_OLD_FIRST_INO, entry(block + 12, EXT2_ROOT_INO, 0, ".."));
    for (uint32_t i = 1; i < lost_blocks; i++) {
        memset(block, 0, block_size);
        write_names(lost_block + i, EXT2_OLD_FIRST_INO, entry(block, 0, 0, ""));
    }

    sb.block_group_nr = 0;
    super_sum();
    write_at(EXT2_SUPER_OFFSET, &sb, sizeof sb);
    if (fsync(fd) < 0 && errno != EINVAL && errno != ENOSYS)
        fail("%s: %s", device, strerror(errno));
    if (close(fd) < 0)
        fail("%s: %s", device, strerror(errno));
    return 0;
}
