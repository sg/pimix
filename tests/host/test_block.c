// The block devices and their cache, run against a device kept in this machine's memory.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "block/bcache.h"
#include "block/block.h"
#include "check.h"
#include "core/pmem.h"
#include "fs/dev.h"
#include "fs/tmpfs.h"
#include "fs/vfs.h"
#include "fs_stubs.h"

#define PAGES        512u
// not a multiple of eight, so that the last piece of the cache is a short one
#define DISK_SECTORS 4100u
#define PART1_START  64u
#define PART1_SIZE   1000u
#define PART2_START  2048u
#define PART2_SIZE   2052u

static uint8_t disk[DISK_SECTORS * SECTOR_SIZE];
// what the device has been asked to do: each call, and the sector each write began at
static unsigned reads, read_sectors, writes;
static uint32_t write_log[4096];
static int fail_writes;
// a sector that cannot be written, and one at whose writing the medium goes; 0 for none
static uint32_t bad_sector, last_sector;
static unsigned part_writes;

static int ram_read(struct blockdev *dev, uint32_t sector, uint32_t count, void *buf)
{
    (void)dev;
    CHECK(sector + count <= DISK_SECTORS);
    reads++;
    read_sectors += count;
    memcpy(buf, disk + (size_t)sector * SECTOR_SIZE, (size_t)count * SECTOR_SIZE);
    return 0;
}

static int ram_write(struct blockdev *dev, uint32_t sector, uint32_t count, const void *buf)
{
    (void)dev;
    CHECK(sector + count <= DISK_SECTORS);
    if (fail_writes || (bad_sector && bad_sector >= sector && bad_sector < sector + count))
        return -EIO;
    if (last_sector && last_sector >= sector && last_sector < sector + count) {
        // another of the same size is put in at once
        blockdev_changed(dev, 0);
        blockdev_changed(dev, DISK_SECTORS);
        return -EIO;
    }
    if (writes < 4096)
        write_log[writes] = sector;
    writes++;
    memcpy(disk + (size_t)sector * SECTOR_SIZE, buf, (size_t)count * SECTOR_SIZE);
    return 0;
}

static int ram_write_parts(struct blockdev *dev, uint32_t sector, const struct block_part *some, unsigned n)
{
    int err = 0;

    part_writes++;
    for (unsigned i = 0; !err && i < n; i++) {
        err = ram_write(dev, sector, some[i].count, some[i].data);
        sector += some[i].count;
    }
    return err;
}

static const struct blockdev_ops ram_ops = { .read = ram_read, .write = ram_write };
static const struct blockdev_ops parts_ops = { .read = ram_read, .write = ram_write, .write_parts = ram_write_parts };
static struct blockdev parts[BLOCK_PARTS_MAX] = {
    { .name = "ram0p1" }, { .name = "ram0p2" }, { .name = "ram0p3" }, { .name = "ram0p4" },
};
static struct blockdev ram = { .name = "ram0", .ops = &ram_ops, .parts = parts };

static void counters_reset(void)
{
    reads = read_sectors = writes = 0;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void partition_entry(unsigned i, uint8_t type, uint32_t start, uint32_t count)
{
    uint8_t *e = disk + 446 + 16 * i;

    memset(e, 0, 16);
    e[4] = type;
    put32(e + 8, start);
    put32(e + 12, count);
}

static void fresh_disk(void)
{
    for (size_t i = 0; i < sizeof disk; i++)
        disk[i] = (uint8_t)(i * 7 + i / SECTOR_SIZE);
    memset(disk, 0, SECTOR_SIZE);
    partition_entry(0, 0x0c, PART1_START, PART1_SIZE);
    partition_entry(1, 0x83, PART2_START, PART2_SIZE);
    // one that reaches past the end of the device, which must not become a partition
    partition_entry(2, 0x83, 4000, 500);
    disk[510] = 0x55;
    disk[511] = 0xaa;
}

static void test_partitions(void)
{
    logged[0] = 0;
    blockdev_changed(&ram, DISK_SECTORS);
    CHECK(ram.sectors == DISK_SECTORS && ram.generation == 1);
    CHECK(parts[0].start == PART1_START && parts[0].sectors == PART1_SIZE && parts[0].type == 0x0c);
    CHECK(parts[1].start == PART2_START && parts[1].sectors == PART2_SIZE && parts[1].type == 0x83);
    CHECK(parts[2].sectors == 0 && parts[3].sectors == 0);
    CHECK(strcmp(logged, "ram0p1: 0 MB, FAT32\nram0p2: 1 MB, Linux\n") == 0);

    // a first sector without the signature is no partition table
    disk[511] = 0;
    blockdev_changed(&ram, DISK_SECTORS);
    CHECK(parts[0].sectors == 0 && parts[1].sectors == 0 && ram.generation == 2);
    disk[511] = 0xaa;
    blockdev_changed(&ram, DISK_SECTORS);
    CHECK(parts[1].sectors == PART2_SIZE);
}

static void test_reading(void)
{
    struct buf a, b;

    counters_reset();
    // the whole piece is read for the first sector asked of it, and never again
    CHECK(buf_get(&ram, 17, 1, BUF_READ, &a) == 0);
    CHECK(reads == 1 && read_sectors == 8 && memcmp(a.data, disk + 17 * SECTOR_SIZE, SECTOR_SIZE) == 0);
    CHECK(buf_get(&ram, 20, 4, BUF_READ, &b) == 0);
    CHECK(reads == 1 && b.data == a.data + 3 * SECTOR_SIZE);
    buf_put(&a);
    buf_put(&b);

    // the device's last piece is four sectors long
    CHECK(buf_get(&ram, 4096, 4, BUF_READ, &a) == 0);
    CHECK(reads == 2 && read_sectors == 12 && memcmp(a.data, disk + 4096 * SECTOR_SIZE, 4 * SECTOR_SIZE) == 0);
    buf_put(&a);

    CHECK(buf_get(&ram, 4096, 5, BUF_READ, &a) == -EINVAL);
    CHECK(buf_get(&ram, 4100, 1, BUF_READ, &a) == -EINVAL);
    CHECK(buf_get(&ram, 6, 4, BUF_READ, &a) == -EINVAL);
    CHECK(buf_get(&ram, 8, 0, BUF_READ, &a) == -EINVAL);

    // a partition's sectors are counted from its own start, and are pieces of their own
    CHECK(buf_get(&parts[0], 0, 8, BUF_READ, &a) == 0);
    CHECK(memcmp(a.data, disk + PART1_START * SECTOR_SIZE, 8 * SECTOR_SIZE) == 0);
    buf_put(&a);
    CHECK(buf_get(&parts[0], PART1_SIZE, 1, BUF_READ, &a) == -EINVAL);
    CHECK(buf_get(&parts[3], 0, 1, BUF_READ, &a) == -ENXIO);
}

static void test_writing(void)
{
    struct buf a, b;
    uint8_t before[SECTOR_SIZE];

    CHECK(bcache_sync(NULL) == 0);
    counters_reset();
    memcpy(before, disk + 803 * SECTOR_SIZE, SECTOR_SIZE);

    // a sector that is to be filled is not read, and its neighbours are when they are wanted
    CHECK(buf_get(&ram, 803, 1, 0, &a) == 0 && reads == 0);
    memset(a.data, 0x5a, SECTOR_SIZE);
    buf_dirty(&a, 0);
    buf_put(&a);
    CHECK(writes == 0 && memcmp(disk + 803 * SECTOR_SIZE, before, SECTOR_SIZE) == 0);
    CHECK(buf_get(&ram, 800, 8, BUF_READ, &b) == 0);
    // two reads, one either side of the sector that was filled
    CHECK(reads == 2 && read_sectors == 7);
    CHECK(b.data[3 * SECTOR_SIZE] == 0x5a && b.data[4 * SECTOR_SIZE - 1] == 0x5a);
    CHECK(memcmp(b.data, disk + 800 * SECTOR_SIZE, 3 * SECTOR_SIZE) == 0);
    CHECK(memcmp(b.data + 4 * SECTOR_SIZE, disk + 804 * SECTOR_SIZE, 4 * SECTOR_SIZE) == 0);
    buf_put(&b);

    // only the changed sector goes to the device
    CHECK(bcache_sync(&ram) == 0);
    CHECK(writes == 1 && write_log[0] == 803 && disk[803 * SECTOR_SIZE] == 0x5a);
    CHECK(bcache_sync(&ram) == 0 && writes == 1);
}

static void change(struct blockdev *dev, uint32_t sector, uint8_t value, int flags)
{
    struct buf b;

    CHECK(buf_get(dev, sector, 1, BUF_READ, &b) == 0);
    b.data[0] = value;
    buf_dirty(&b, flags);
    buf_put(&b);
}

static void test_order(void)
{
    CHECK(bcache_sync(NULL) == 0);
    counters_reset();
    // files' contents go first and file systems' records after, each from the lowest sector
    change(&ram, 3000, 1, BUF_META);
    change(&ram, 2000, 2, 0);
    change(&ram, 1000, 3, BUF_META);
    change(&ram, 1001, 4, 0);
    change(&ram, 40, 5, 0);
    change(&ram, 41, 6, 0);
    CHECK(writes == 0);
    CHECK(bcache_sync(NULL) == 0);
    CHECK(writes == 5);
    CHECK(write_log[0] == 40 && write_log[1] == 1001 && write_log[2] == 2000);
    CHECK(write_log[3] == 1000 && write_log[4] == 3000);
    CHECK(disk[3000 * SECTOR_SIZE] == 1 && disk[41 * SECTOR_SIZE] == 6);

    // a sector changed again as a file's contents is no longer a record
    change(&ram, 1000, 7, 0);
    change(&ram, 8, 8, BUF_META);
    counters_reset();
    CHECK(bcache_sync(NULL) == 0);
    CHECK(writes == 2 && write_log[0] == 1000 && write_log[1] == 8);
}

static void test_making_room(void)
{
    struct buf held[BCACHE_PIECES], b;

    CHECK(bcache_sync(NULL) == 0);
    change(&ram, 16, 0x77, 0);
    counters_reset();
    // more pieces than the cache holds: the changed one is written when its turn comes to
    // make room, and read again when it is wanted
    for (uint32_t i = 0; i < BCACHE_PIECES + 4; i++) {
        CHECK(buf_get(&ram, 1024 + i * 8, 1, BUF_READ, &b) == 0);
        buf_put(&b);
    }
    CHECK(writes == 1 && write_log[0] == 16 && disk[16 * SECTOR_SIZE] == 0x77);
    counters_reset();
    CHECK(buf_get(&ram, 16, 1, BUF_READ, &b) == 0 && reads == 1 && b.data[0] == 0x77);
    buf_put(&b);

    // every piece can be in use at once, and what was in each is still there afterwards
    for (uint32_t i = 0; i < BCACHE_PIECES; i++) {
        CHECK(buf_get(&ram, i * 8, 1, BUF_READ, &held[i]) == 0);
        held[i].data[1] = (uint8_t)i;
        buf_dirty(&held[i], 0);
    }
    for (uint32_t i = 0; i < BCACHE_PIECES; i++) {
        CHECK(held[i].data[1] == (uint8_t)i);
        buf_put(&held[i]);
    }
    CHECK(bcache_sync(NULL) == 0);
    for (uint32_t i = 1; i < BCACHE_PIECES; i++)
        CHECK(disk[i * 8 * SECTOR_SIZE + 1] == (uint8_t)i);
    // the partition table was among them
    fresh_disk();
    bcache_drop(&ram);
}

static void test_bytes(void)
{
    static uint8_t model[sizeof disk], got[20000];
    unsigned seed = 12345;

    CHECK(bcache_sync(NULL) == 0);
    memcpy(model, disk, sizeof disk);
    // reads and writes of any length at any place against a copy: some through a partition
    // and the rest through the part of the whole device that lies before it, since the two
    // are held apart until they are written
    for (int round = 0; round < 3000; round++) {
        seed = seed * 1103515245u + 12345u;
        struct blockdev *dev = (seed >> 8) % 3 == 0 ? &parts[1] : &ram;
        size_t base = dev == &ram ? 0 : PART2_START * SECTOR_SIZE;
        size_t size = (size_t)(dev == &ram ? PART2_START : dev->sectors) * SECTOR_SIZE;
        seed = seed * 1103515245u + 12345u;
        size_t offset = (seed >> 4) % size;
        seed = seed * 1103515245u + 12345u;
        size_t n = (seed >> 6) % sizeof got;
        size_t fits = n < size - offset ? n : size - offset;

        // only a partition ends where the reads and writes here must
        if (dev == &ram)
            n = fits;

        if ((seed >> 20) & 1) {
            for (size_t i = 0; i < n; i++)
                got[i] = (uint8_t)(seed + i * 13);
            CHECK(bcache_write(dev, offset, got, n) == (long)fits);
            memcpy(model + base + offset, got, fits);
        } else {
            CHECK(bcache_read(dev, offset, got, n) == (long)fits);
            if (memcmp(got, model + base + offset, fits) != 0) {
                CHECK(!"what was read is what was written");
                break;
            }
        }
        if (round % 500 == 499)
            CHECK(bcache_sync(round % 1000 == 999 ? NULL : dev) == 0);
    }
    CHECK(bcache_sync(NULL) == 0);
    CHECK(memcmp(disk, model, sizeof disk) == 0);
    bcache_drop(&ram);
    CHECK(bcache_read(&ram, sizeof disk, got, 10) == 0);
    CHECK(bcache_read(&ram, sizeof disk - 3, got, 10) == 3);
    CHECK(bcache_write(&ram, sizeof disk, got, 10) == -ENOSPC);
    fresh_disk();
    bcache_drop(&ram);
}

// Changes every sector from one up to another.
static void change_all(uint32_t from, uint32_t to, uint8_t value)
{
    for (uint32_t i = from; i < to; i++)
        change(&ram, i, value, 0);
}

static void test_writing_together(void)
{
    CHECK(bcache_sync(NULL) == 0);
    ram.ops = &parts_ops;

    // pieces that follow one another are given to the device together, up to where a sector is missing
    change_all(1604, 1620, 1);
    change_all(1621, 1626, 1);
    // a record between contents is not written with them
    change(&ram, 1630, 1, BUF_META);
    counters_reset();
    part_writes = 0;
    CHECK(bcache_sync(NULL) == 0 && part_writes == 3);
    CHECK(write_log[0] == 1604 && write_log[writes - 1] == 1630);
    for (uint32_t i = 1604; i < 1626; i++)
        CHECK(i == 1620 || disk[i * SECTOR_SIZE] == 1);

    // of those written together only the piece that cannot be written is lost
    change_all(1600, 1632, 2);
    bad_sector = 1610;
    logged[0] = 0;
    CHECK(bcache_sync(NULL) == -EIO);
    CHECK(strcmp(logged, "ram0: sectors from 1608 could not be written (error 5) and are lost\n") == 0);
    CHECK(disk[1607 * SECTOR_SIZE] == 2 && disk[1616 * SECTOR_SIZE] == 2 && disk[1631 * SECTOR_SIZE] == 2);
    CHECK(disk[1610 * SECTOR_SIZE] == 1);
    bad_sector = 0;

    // what was for a medium that has gone is not written to the one that came after it
    change_all(1600, 1632, 3);
    last_sector = 1610;
    CHECK(bcache_sync(NULL) == -ENXIO);
    CHECK(disk[1616 * SECTOR_SIZE] == 2 && disk[1631 * SECTOR_SIZE] == 2);
    last_sector = 0;
    counters_reset();
    CHECK(bcache_sync(NULL) == 0 && writes == 0);

    ram.ops = &ram_ops;
    fresh_disk();
    bcache_drop(&ram);
}

static void test_errors_and_removal(void)
{
    struct buf b;

    CHECK(bcache_sync(NULL) == 0);
    // what cannot be written is reported once and given up
    change(&ram, 100, 9, 0);
    fail_writes = 1;
    logged[0] = 0;
    CHECK(bcache_sync(NULL) == -EIO);
    CHECK(strcmp(logged, "ram0: sectors from 100 could not be written (error 5) and are lost\n") == 0);
    fail_writes = 0;
    counters_reset();
    CHECK(bcache_sync(NULL) == 0 && writes == 0);

    // a medium that goes takes with it what was waiting to be written to it
    change(&parts[1], 7, 1, 0);
    change(&ram, 300, 1, 0);
    CHECK(buf_get(&ram, 500, 1, BUF_READ, &b) == 0);
    logged[0] = 0;
    blockdev_changed(&ram, 0);
    CHECK(strcmp(logged, "ram0: removed with 2 sectors not yet written, which are lost\n") == 0);
    // a piece in use at that moment can still be let go, and changing it does nothing
    buf_dirty(&b, 0);
    buf_put(&b);
    counters_reset();
    CHECK(bcache_sync(NULL) == 0 && writes == 0);
    CHECK(buf_get(&ram, 500, 1, BUF_READ, &b) == -ENXIO);
    CHECK(buf_get(&parts[1], 0, 1, BUF_READ, &b) == -ENXIO);
    CHECK(bcache_read(&ram, 0, logged, 4) == 0);
    logged[0] = 0;
    blockdev_changed(&ram, DISK_SECTORS);
    CHECK(buf_get(&parts[1], 0, 1, BUF_READ, &b) == 0);
    buf_put(&b);
}

static void test_files(void)
{
    char text[64];
    uint64_t size = 0;
    uint32_t start = 0;
    int sector = 0, fd, whole, other;
    int64_t at;
    struct pimix_stat st;
    struct vnode *v;

    CHECK(vfs_stat("/dev/ram0p2", 1, &st) == 0 && S_ISBLK(st.mode) && (st.mode & 0777) == 0660);
    CHECK(vfs_lookup("/dev/ram0p2", 1, &v) == 0 && blockdev_of(v) == &parts[1]);
    vnode_put(v);
    CHECK(vfs_lookup("/dev/null", 1, &v) == 0 && blockdev_of(v) == NULL);
    vnode_put(v);

    CHECK(vfs_open("/dev/ram0p4", PIMIX_O_RDONLY, 0) == -ENXIO);
    fd = vfs_open("/dev/ram0p2", PIMIX_O_RDWR, 0);
    CHECK(fd >= 0);
    CHECK(vfs_ioctl(fd, PIMIX_BLKGETSIZE64, &size) == 0 && size == (uint64_t)PART2_SIZE * SECTOR_SIZE);
    CHECK(vfs_ioctl(fd, PIMIX_BLKSSZGET, &sector) == 0 && sector == 512);
    CHECK(vfs_ioctl(fd, PIMIX_BLKGETSTART, &start) == 0 && start == PART2_START);
    CHECK(vfs_ioctl(fd, PIMIX_BLKGETSIZE64, NULL) == -EFAULT);
    CHECK(vfs_ioctl(fd, PIMIX_TCGETS, text) == -ENOTTY);

    // a position, as a file has
    at = 0;
    CHECK(vfs_lseek(fd, &at, 2) == 0 && at == (int64_t)PART2_SIZE * SECTOR_SIZE);
    CHECK(vfs_read(fd, text, 10) == 0);
    at = 1000;
    CHECK(vfs_lseek(fd, &at, 0) == 0 && vfs_write(fd, "written to a device", 19) == 19);
    at = -19;
    CHECK(vfs_lseek(fd, &at, 1) == 0 && at == 1000);
    CHECK(vfs_read(fd, text, 19) == 19 && memcmp(text, "written to a device", 19) == 0);
    CHECK(vfs_pread(fd, text, 7, 1008) == 7 && memcmp(text, "to a de", 7) == 0);
    CHECK(vfs_pwrite(fd, "TO", 2, 1008) == 2);
    at = 0;
    CHECK(vfs_lseek(fd, &at, 1) == 0 && at == 1019);

    // the whole device is another view of the same sectors only once they have been written,
    // which closing the file does
    CHECK(memcmp(disk + PART2_START * SECTOR_SIZE + 1000, "written", 7) != 0);
    CHECK(vfs_close(fd) == 0);
    CHECK(memcmp(disk + PART2_START * SECTOR_SIZE + 1000, "written TO a device", 19) == 0);

    // what was read through the whole device before that is read again when it is next opened
    whole = vfs_open("/dev/ram0", PIMIX_O_RDONLY, 0);
    CHECK(vfs_pread(whole, text, 7, PART2_START * SECTOR_SIZE + 1000) == 7 && memcmp(text, "written", 7) == 0);
    fd = vfs_open("/dev/ram0p2", PIMIX_O_WRONLY, 0);
    CHECK(vfs_pwrite(fd, "WRITTEN", 7, 1000) == 7 && vfs_close(fd) == 0);
    CHECK(vfs_pread(whole, text, 7, PART2_START * SECTOR_SIZE + 1000) == 7 && memcmp(text, "written", 7) == 0);
    CHECK(vfs_close(whole) == 0);
    whole = vfs_open("/dev/ram0", PIMIX_O_RDONLY, 0);
    CHECK(vfs_pread(whole, text, 7, PART2_START * SECTOR_SIZE + 1000) == 7 && memcmp(text, "WRITTEN", 7) == 0);
    CHECK(vfs_close(whole) == 0);

    // a mounted file system has its device to itself for writing
    parts[1].mounted = 1;
    CHECK(vfs_open("/dev/ram0p2", PIMIX_O_RDWR, 0) == -EBUSY);
    CHECK(vfs_open("/dev/ram0", PIMIX_O_WRONLY, 0) == -EBUSY);
    fd = vfs_open("/dev/ram0p2", PIMIX_O_RDONLY, 0);
    whole = vfs_open("/dev/ram0", PIMIX_O_RDONLY, 0);
    other = vfs_open("/dev/ram0p1", PIMIX_O_RDWR, 0);
    CHECK(fd >= 0 && whole >= 0 && other >= 0);
    CHECK(vfs_ioctl(whole, PIMIX_BLKRRPART, NULL) == -EBUSY);
    parts[1].mounted = 0;

    // a new partition table: files open on the partitions as they were are of no more use
    partition_entry(0, 0x83, PART1_START, 500);
    partition_entry(1, 0, 0, 0);
    CHECK(vfs_close(whole) == 0);
    whole = vfs_open("/dev/ram0", PIMIX_O_RDWR, 0);
    CHECK(vfs_pwrite(whole, disk, SECTOR_SIZE, 0) == SECTOR_SIZE);
    logged[0] = 0;
    CHECK(vfs_ioctl(whole, PIMIX_BLKRRPART, NULL) == 0);
    CHECK(strcmp(logged, "ram0p1: 0 MB, Linux\n") == 0);
    CHECK(parts[0].sectors == 500 && parts[1].sectors == 0);
    CHECK(vfs_read(fd, text, 4) == -EIO && vfs_write(other, text, 4) == -EIO);
    CHECK(vfs_ioctl(other, PIMIX_BLKGETSIZE64, &size) == -EIO);
    at = 0;
    CHECK(vfs_lseek(other, &at, 2) == -EIO);
    CHECK(vfs_pread(whole, text, 2, 510) == 2 && (uint8_t)text[0] == 0x55);
    CHECK(vfs_ioctl(whole, PIMIX_BLKFLSBUF, NULL) == 0);
    CHECK(vfs_close(fd) == 0 && vfs_close(other) == 0 && vfs_close(whole) == 0);

    // a device that cannot be written
    ram.readonly = 1;
    blockdev_changed(&ram, DISK_SECTORS);
    CHECK(vfs_open("/dev/ram0p1", PIMIX_O_RDWR, 0) == -EROFS);
    fd = vfs_open("/dev/ram0p1", PIMIX_O_RDONLY, 0);
    CHECK(fd >= 0 && vfs_read(fd, text, 4) == 4 && vfs_close(fd) == 0);
    CHECK(bcache_write(&parts[0], 0, text, 4) == -EROFS);
    ram.readonly = 0;
}

int main(void)
{
    void *memory = aligned_alloc(PMEM_PAGE_SIZE, PAGES * PMEM_PAGE_SIZE);
    long live;

    pmem_init((uintptr_t)memory, PAGES * PMEM_PAGE_SIZE);
    vfs_init();
    CHECK(vfs_mount(tmpfs_create(), "/") == 0);
    CHECK(dev_init() == 0);
    CHECK(bcache_init() == 0);
    CHECK(blockdev_register(&ram) == 0);
    live = blocks_live;

    fresh_disk();
    test_partitions();
    test_reading();
    test_writing();
    test_order();
    test_making_room();
    test_bytes();
    test_writing_together();
    test_errors_and_removal();
    test_files();
    CHECK(blocks_live == live);
    free(memory);
    return check_result("block");
}
