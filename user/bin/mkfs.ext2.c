// mkfs.ext2: makes an empty ext2 file system on a block device, or in a file that is to be
// used as one.
//
//   mkfs.ext2 [-b BLOCKSIZE] [-i BYTES_PER_INODE] [-L LABEL] [-q] DEVICE [BLOCKS]
//
// The file system is one that Linux and e2fsprogs take as their own: revision 1 with
// 128-byte inodes and the filetype, sparse_super and large_file features. Nothing of it is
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

#include "ext2.h"

// lost+found is made with room for a few hundred names, so that fsck seldom has to find it
// more when it has files to put there
#define LOST_FOUND_BYTES 16384u
// a last group with less than its own records and this much besides is left off
#define SMALLEST_REMAINDER 50u
// fsck.ext2 keeps a byte for every inode in memory, of which there is little, so a large card
// is not given all the inodes its size would allow
#define MOST_INODES 262144u
#define ZERO_CHUNK 16384u

static const char *device;
static int fd;
static uint32_t block_size, blocks, first_data, per_group, groups, inodes_per_group, table_blocks, gdt_blocks;
static struct ext2_super sb;
static struct ext2_group *descriptors;
static uint8_t *block, *zeros;

static void fail(const char *fmt, ...)
{
    va_list ap;

    fprintf(stderr, "mkfs.ext2: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static void usage(void)
{
    fprintf(stderr, "usage: mkfs.ext2 [-b blocksize] [-i bytes-per-inode] [-L label] [-q] device [blocks]\n");
    exit(1);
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
    uint32_t per_block = block_size / EXT2_OLD_INODE_SIZE;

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
        // whole blocks of the inode table, and no more inodes than a bitmap block has bits
        each = (each + per_block - 1) / per_block * per_block;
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

int main(int argc, char **argv)
{
    uint64_t bytes_per_inode = 0, size, given = 0;
    const char *label = "";
    int quiet = 0, opt, chose_block_size = 0;
    char *end;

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
        fail("%s: too large for ext2 with blocks of %u bytes", device, (unsigned)block_size);
    blocks = (uint32_t)(size / block_size);
    first_data = block_size == 1024 ? 1 : 0;

    sb.feature_incompat = EXT2_INCOMPAT_FILETYPE;
    sb.feature_ro_compat = EXT2_RO_COMPAT_SPARSE | EXT2_RO_COMPAT_LARGE_FILE;
    lay_out(bytes_per_inode, capped);

    uint32_t now = (uint32_t)time(NULL);
    uint32_t lost_blocks = LOST_FOUND_BYTES / block_size;
    if (lost_blocks > EXT2_NDIR)
        lost_blocks = EXT2_NDIR;
    uint32_t root_block = group_start(0) + group_overhead(0), lost_block = root_block + 1;
    if (group_size(0) < group_overhead(0) + 1 + lost_blocks + 1)
        fail("%s: too small for a file system", device);

    descriptors = calloc(gdt_blocks, block_size);
    block = malloc(block_size);
    zeros = calloc(1, ZERO_CHUNK);
    if (!descriptors || !block || !zeros)
        fail("out of memory");

    uint32_t free_blocks = 0, free_inodes = 0;
    for (uint32_t g = 0; g < groups; g++) {
        uint32_t at = group_start(g) + (ext2_group_has_super(&sb, g) ? 1 + gdt_blocks : 0);
        uint32_t used = group_overhead(g) + (g == 0 ? 1 + lost_blocks : 0);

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
    sb.inode_size = EXT2_OLD_INODE_SIZE;
    fill_uuid(sb.uuid);
    memcpy(sb.volume_name, label, strlen(label));

    if (!quiet)
        printf("%s: %u blocks of %u bytes in %u group%s, %u inodes\n", device, (unsigned)blocks, (unsigned)block_size,
               (unsigned)groups, groups == 1 ? "" : "s", (unsigned)sb.inodes_count);

    // Whatever was at the start before, a boot sector or another file system's first block,
    // must not be taken for what the device now holds; the superblock itself is written last,
    // so that a run that is cut short leaves nothing that passes for a file system.
    write_at(0, zeros, EXT2_SUPER_OFFSET + EXT2_SUPER_SIZE);

    for (uint32_t g = 0; g < groups; g++) {
        uint32_t start = group_start(g), size_here = group_size(g);
        uint32_t used = group_overhead(g) + (g == 0 ? 1 + lost_blocks : 0);

        if (ext2_group_has_super(&sb, g)) {
            if (g > 0) {
                memset(block, 0, block_size);
                sb.block_group_nr = (uint16_t)g;
                memcpy(block, &sb, block_size < sizeof sb ? block_size : sizeof sb);
                write_block(start, block);
            }
            for (uint32_t i = 0; i < gdt_blocks; i++)
                write_block(start + 1 + i, (uint8_t *)descriptors + (size_t)i * block_size);
        }

        memset(block, 0, block_size);
        set_bits(block, 0, used);
        // the bits past the end of a short last group stand for blocks that are not there
        set_bits(block, size_here, 8 * block_size);
        write_block(descriptors[g].block_bitmap, block);

        memset(block, 0, block_size);
        if (g == 0)
            set_bits(block, 0, EXT2_OLD_FIRST_INO);
        set_bits(block, inodes_per_group, 8 * block_size);
        write_block(descriptors[g].inode_bitmap, block);

        uint64_t table = (uint64_t)descriptors[g].inode_table * block_size;
        uint64_t left = (uint64_t)table_blocks * block_size;
        while (left) {
            size_t part = left < ZERO_CHUNK ? (size_t)left : ZERO_CHUNK;

            write_at(table, zeros, part);
            table += part;
            left -= part;
        }
        if (!quiet && groups > 8 && isatty(1)) {
            printf("\rgroup %u of %u", (unsigned)(g + 1), (unsigned)groups);
            fflush(stdout);
        }
    }
    if (!quiet && groups > 8 && isatty(1))
        printf("\n");

    // the root directory, and lost+found in it
    struct ext2_inode table[EXT2_OLD_FIRST_INO];
    memset(table, 0, sizeof table);
    struct ext2_inode *root = &table[EXT2_ROOT_INO - 1], *lost = &table[EXT2_OLD_FIRST_INO - 1];
    root->mode = EXT2_S_IFDIR | 0755;
    root->size = block_size;
    root->atime = root->ctime = root->mtime = now;
    root->links_count = 3;
    root->blocks = block_size / 512;
    root->block[0] = root_block;
    lost->mode = EXT2_S_IFDIR | 0700;
    lost->size = lost_blocks * block_size;
    lost->atime = lost->ctime = lost->mtime = now;
    lost->links_count = 2;
    lost->blocks = lost_blocks * (block_size / 512);
    for (uint32_t i = 0; i < lost_blocks; i++)
        lost->block[i] = lost_block + i;
    write_at((uint64_t)descriptors[0].inode_table * block_size, table, sizeof table);

    memset(block, 0, block_size);
    entry(block, EXT2_ROOT_INO, 12, ".");
    entry(block + 12, EXT2_ROOT_INO, 12, "..");
    entry(block + 24, EXT2_OLD_FIRST_INO, (uint16_t)(block_size - 24), "lost+found");
    write_block(root_block, block);
    memset(block, 0, block_size);
    entry(block, EXT2_OLD_FIRST_INO, 12, ".");
    entry(block + 12, EXT2_ROOT_INO, (uint16_t)(block_size - 12), "..");
    write_block(lost_block, block);
    memset(block, 0, block_size);
    entry(block, 0, (uint16_t)block_size, "");
    for (uint32_t i = 1; i < lost_blocks; i++)
        write_block(lost_block + i, block);

    sb.block_group_nr = 0;
    write_at(EXT2_SUPER_OFFSET, &sb, sizeof sb);
    if (fsync(fd) < 0 && errno != EINVAL && errno != ENOSYS)
        fail("%s: %s", device, strerror(errno));
    if (close(fd) < 0)
        fail("%s: %s", device, strerror(errno));
    return 0;
}
