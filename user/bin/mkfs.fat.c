// mkfs.fat: makes an empty FAT file system on a block device, or in a file of the size the
// file system is to have. Whatever was there is lost.
//
//   mkfs.fat [-F 16|32] [-n LABEL] [-s SECTORS_PER_CLUSTER] DEVICE
//
// FAT32 is made unless the volume is too small for the 65525 clusters FAT32 must have, and
// then FAT16. The smallest volume is about 2 MB, since FAT12 is not made.

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __pimix__
#include <pimix/abi.h>
#include <sys/ioctl.h>
#endif

#define SECTOR       512
#define FAT_COPIES   2
#define ROOT_ENTRIES 512
// the counts of clusters by which every system tells the kinds of FAT apart
#define FAT16_MIN    4085u
#define FAT16_MAX    65524u
#define FAT32_MAX    0x0ffffff4u
#define MOUNTS       "/proc/mounts"

struct layout {
    int fat32;
    uint32_t total, hidden, per_cluster, reserved, fat_sectors, root_sectors, clusters;
};

static const char *device;
static int fd;
static uint8_t block[8 * SECTOR];

static void fail(const char *what)
{
    fprintf(stderr, "mkfs.fat: %s: %s\n", device, what);
    exit(1);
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

static void write_at(uint32_t sector, const uint8_t *data, uint32_t count)
{
    size_t left = (size_t)count * SECTOR;
    off_t at = (off_t)sector * SECTOR;

    while (left) {
        ssize_t n = pwrite(fd, data, left, at);

        if (n <= 0)
            fail(n < 0 ? strerror(errno) : "could not be written");
        data += n;
        at += n;
        left -= (size_t)n;
    }
}

static void clear(uint32_t sector, uint32_t count)
{
    memset(block, 0, sizeof block);
    while (count) {
        uint32_t n = count < 8 ? count : 8;

        write_at(sector, block, n);
        sector += n;
        count -= n;
    }
}

// Works out the sizes of the parts for the kind and cluster size the layout has. A few more
// sectors than are needed are kept before the tables where that makes the first cluster
// begin at a multiple of the cluster size, so that a system which reads 4 KB at a time
// reads whole clusters.
static void lay_out(struct layout *l)
{
    uint32_t entry = l->fat32 ? 4 : 2, least = l->fat32 ? 32 : 1, size = l->per_cluster;

    l->root_sectors = l->fat32 ? 0 : ROOT_ENTRIES * 32 / SECTOR;
    l->clusters = 0;
    for (uint32_t more = 0; more < 2 * size; more++) {
        uint32_t fixed = least + more + l->root_sectors;
        uint64_t data, tables;
        int aligned;

        if (l->total <= fixed)
            return;
        data = l->total - fixed;
        // the least that holds an entry for each cluster the rest then has room for
        tables = ((data + 2 * size) * entry + (uint64_t)size * SECTOR + FAT_COPIES * entry - 1) /
                 ((uint64_t)size * SECTOR + FAT_COPIES * entry);
        if (data <= FAT_COPIES * tables)
            return;
        aligned = (fixed + FAT_COPIES * tables) % size == 0;
        if (!more || aligned) {
            l->reserved = least + more;
            l->fat_sectors = (uint32_t)tables;
            l->clusters = (uint32_t)((data - FAT_COPIES * tables) / size);
        }
        if (aligned)
            return;
    }
}

static int fits(const struct layout *l)
{
    return l->fat32 ? l->clusters > FAT16_MAX && l->clusters <= FAT32_MAX
                    : l->clusters >= FAT16_MIN && l->clusters <= FAT16_MAX;
}

// The cluster sizes Windows gives volumes of each size, which other systems expect.
static uint32_t usual_size(int fat32, uint32_t total)
{
    static const uint32_t limits32[] = { 532480, 16777216, 33554432, 67108864 };
    static const uint32_t sizes32[] = { 1, 8, 16, 32, 64 };
    uint32_t size = 2, limit = 32680;

    if (fat32) {
        unsigned i = 0;

        while (i < 4 && total > limits32[i])
            i++;
        return sizes32[i];
    }
    while (size < 128 && total > limit) {
        size *= 2;
        limit = size == 4 ? 262144 : limit * 2;
    }
    return size;
}

// Chooses the cluster size, where none was asked for, and for want 0 the kind as well.
static void choose(struct layout *l, int want, uint32_t size)
{
    for (int fat32 = want != 16; fat32 >= (want != 32 ? 0 : 1); fat32--) {
        l->fat32 = fat32;
        l->per_cluster = size ? size : usual_size(fat32, l->total);
        lay_out(l);
        while (!size && !fat32 && l->clusters > FAT16_MAX && l->per_cluster < 128) {
            l->per_cluster *= 2;
            lay_out(l);
        }
        while (!size && l->clusters < (fat32 ? FAT16_MAX + 1 : FAT16_MIN) && l->per_cluster > 1) {
            l->per_cluster /= 2;
            lay_out(l);
        }
        if (fits(l))
            return;
    }
    if (size)
        fail(want == 32   ? "FAT32 cannot have clusters of that size on a volume of this size"
             : want == 16 ? "FAT16 cannot have clusters of that size on a volume of this size"
                          : "no FAT can have clusters of that size on a volume of this size");
    if (l->fat32)
        fail("too small for FAT32, which needs 65525 clusters");
    fail(l->clusters > FAT16_MAX ? "too large for FAT16" : "too small: FAT16 needs 4085 clusters, about 2 MB");
}

static void boot_sector(uint8_t *b, const struct layout *l, const char *label, uint32_t id)
{
    uint8_t *x = b + (l->fat32 ? 64 : 36);
    int short_total = !l->fat32 && l->total < 65536;

    memset(b, 0, SECTOR);
    // a jump over the fields to code that does nothing, for a PC told to start from this
    b[0] = 0xeb;
    b[1] = (uint8_t)(x + 26 - b - 2);
    b[2] = 0x90;
    x[26] = 0xeb;
    x[27] = 0xfe;
    memcpy(b + 3, "mkfs.fat", 8);
    put16(b + 11, SECTOR);
    b[13] = (uint8_t)l->per_cluster;
    put16(b + 14, l->reserved);
    b[16] = FAT_COPIES;
    put16(b + 17, l->fat32 ? 0 : ROOT_ENTRIES);
    put16(b + 19, short_total ? l->total : 0);
    b[21] = 0xf8;
    put16(b + 22, l->fat32 ? 0 : l->fat_sectors);
    // no card has tracks and heads, and these are what a PC pretends it has
    put16(b + 24, 63);
    put16(b + 26, 255);
    put32(b + 28, l->hidden);
    put32(b + 32, short_total ? 0 : l->total);
    if (l->fat32) {
        put32(b + 36, l->fat_sectors);
        put32(b + 44, 2);
        put16(b + 48, 1);
        put16(b + 50, 6);
    }
    x[0] = 0x80;
    x[2] = 0x29;
    put32(x + 3, id);
    memcpy(x + 7, label, 11);
    memcpy(x + 18, l->fat32 ? "FAT32   " : "FAT16   ", 8);
    b[510] = 0x55;
    b[511] = 0xaa;
}

static void info_sector(uint8_t *b, const struct layout *l)
{
    memset(b, 0, SECTOR);
    put32(b, 0x41615252);
    put32(b + 484, 0x61417272);
    // all are free but the root directory's one, and the search for a free one starts after it
    put32(b + 488, l->clusters - 1);
    put32(b + 492, 3);
    put32(b + 508, 0xaa550000);
}

// A label is at most 11 of the characters a short file name may have, and spaces.
static int label_set(char *out, const char *text)
{
    size_t n = strlen(text);

    if (!n || n > 11 || text[0] == ' ')
        return -1;
    memset(out, ' ', 11);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)text[i];

        if (c < 0x20 || c >= 0x7f || strchr("\"*+,./:;<=>?[\\]|", c))
            return -1;
        out[i] = (char)toupper(c);
    }
    return 0;
}

static void label_entry(uint8_t *e, const char *label)
{
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);

    memcpy(e, label, 11);
    e[11] = 0x08;
    // FAT has no dates before 1980, which is what a clock that was never set gives
    if (tm && tm->tm_year >= 80) {
        put16(e + 22, (uint32_t)(tm->tm_hour << 11 | tm->tm_min << 5 | tm->tm_sec / 2));
        put16(e + 24, (uint32_t)((tm->tm_year - 80) << 9 | (tm->tm_mon + 1) << 5 | tm->tm_mday));
    } else {
        put16(e + 24, 1 << 5 | 1);
    }
}

static void refuse_mounted(void)
{
    static char line[300], source[128], dir[128];
    FILE *f = fopen(MOUNTS, "r");

    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "%127s %127s", source, dir) == 2 && strcmp(source, device) == 0) {
            fprintf(stderr, "mkfs.fat: %s is mounted on %s\n", device, dir);
            exit(1);
        }
    }
    if (f)
        fclose(f);
}

static void usage(void)
{
    fprintf(stderr, "usage: mkfs.fat [-F 16|32] [-n LABEL] [-s SECTORS_PER_CLUSTER] DEVICE\n");
    exit(2);
}

int main(int argc, char *argv[])
{
    struct layout l = { 0 };
    char label[12] = "NO NAME    ";
    int opt, want = 0, labelled = 0;
    uint32_t size = 0, first, root;
    off_t bytes;

    while ((opt = getopt(argc, argv, "F:n:s:")) != -1) {
        switch (opt) {
        case 'F':
            want = atoi(optarg);
            if (want != 16 && want != 32)
                usage();
            break;
        case 'n':
            if (label_set(label, optarg) < 0) {
                fprintf(stderr, "mkfs.fat: a label is 1 to 11 letters, digits and spaces\n");
                return 2;
            }
            labelled = 1;
            break;
        case 's':
            size = (uint32_t)atoi(optarg);
            if (!size || size > 128 || (size & (size - 1))) {
                fprintf(stderr, "mkfs.fat: a cluster is 1, 2, 4, 8, 16, 32, 64 or 128 sectors\n");
                return 2;
            }
            break;
        default:
            usage();
        }
    }
    if (optind != argc - 1)
        usage();
    device = argv[optind];
    refuse_mounted();
    fd = open(device, O_RDWR);
    if (fd < 0)
        fail(strerror(errno));
    bytes = lseek(fd, 0, SEEK_END);
    if (bytes < 0)
        fail(strerror(errno));
    if (bytes / SECTOR > 0xffffffffll)
        fail("too large for FAT, which ends at 2 TB");
    l.total = (uint32_t)(bytes / SECTOR);
#ifdef __pimix__
    // a PC that starts from a partition is told by this where on the card the partition is
    if (ioctl(fd, PIMIX_BLKGETSTART, &l.hidden) < 0)
        l.hidden = 0;
#endif
    choose(&l, want, size);
    first = l.reserved + FAT_COPIES * l.fat_sectors;
    root = l.fat32 ? l.per_cluster : l.root_sectors;

    // The first sector is written last, so that a volume left half made is not taken for one.
    clear(0, first + root);
    memset(block, 0, SECTOR);
    if (l.fat32) {
        put32(block, 0x0ffffff8);
        put32(block + 4, 0x0fffffff);
        put32(block + 8, 0x0fffffff);
    } else {
        put32(block, 0xfffffff8);
    }
    for (unsigned copy = 0; copy < FAT_COPIES; copy++)
        write_at(l.reserved + copy * l.fat_sectors, block, 1);
    if (labelled) {
        memset(block, 0, SECTOR);
        label_entry(block, label);
        write_at(first, block, 1);
    }
    if (l.fat32) {
        info_sector(block, &l);
        write_at(1, block, 1);
        write_at(7, block, 1);
    }
    boot_sector(block, &l, label, (uint32_t)time(NULL) ^ (uint32_t)getpid() << 16 ^ l.total);
    if (l.fat32)
        write_at(6, block, 1);
    write_at(0, block, 1);
    if (fsync(fd) < 0 || close(fd) < 0)
        fail(strerror(errno));
    printf("%s: FAT%d, %lu clusters of %lu bytes", device, l.fat32 ? 32 : 16, (unsigned long)l.clusters,
           (unsigned long)l.per_cluster * SECTOR);
    if (labelled) {
        int n = 11;

        while (label[n - 1] == ' ')
            n--;
        printf(", label %.*s", n, label);
    }
    printf("\n");
    return 0;
}
