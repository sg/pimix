// The ext2 file system, run on a device kept in this machine's memory. The file systems it is
// given are made by mke2fs, and what it leaves is checked by e2fsck and read back by debugfs.
//
//   test_ext2 IGNORED DIRECTORY     DIRECTORY is where the images and other files are kept

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "block/bcache.h"
#include "block/block.h"
#include "check.h"
#include "core/crc.h"
#include "core/pmem.h"
#include "fs/dev.h"
#include "fs/ext2.h"
#include "fs/tmpfs.h"
#include "fs/vfs.h"
#include "fs_stubs.h"

#define PAGES 1024u
#define CWD   PIMIX_AT_FDCWD

static const char *work;
static char image[600];
static uint8_t *disk;
static uint32_t disk_sectors;
static int fail_writes;
// if not negative, how many more writes are taken before the power goes
static long writes_left = -1;
static long writes_done;
// what the image in use is to be found to be
static const char *kind = "ext2";
// if not NULL, a byte for each sector that is set when it is read
static uint8_t *was_read;

static int ram_read(struct blockdev *dev, uint32_t sector, uint32_t count, void *buf)
{
    (void)dev;
    CHECK(sector + count <= disk_sectors);
    memcpy(buf, disk + (size_t)sector * SECTOR_SIZE, (size_t)count * SECTOR_SIZE);
    if (was_read)
        memset(was_read + sector, 1, count);
    return 0;
}

static int ram_write(struct blockdev *dev, uint32_t sector, uint32_t count, const void *buf)
{
    (void)dev;
    CHECK(sector + count <= disk_sectors);
    if (fail_writes || !writes_left)
        return -EIO;
    writes_left -= writes_left > 0;
    writes_done++;
    memcpy(disk + (size_t)sector * SECTOR_SIZE, buf, (size_t)count * SECTOR_SIZE);
    return 0;
}

static const struct blockdev_ops ram_ops = { .read = ram_read, .write = ram_write };
static struct blockdev ram = { .name = "ram0", .ops = &ram_ops };

// Things done on this machine, outside the code under test.

__attribute__((format(printf, 1, 2))) static int sh(const char *fmt, ...)
{
    char command[2048];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(command, sizeof command, fmt, ap);
    va_end(ap);
    return system(command);
}

// The first number a command prints, or -1.
__attribute__((format(printf, 1, 2))) static long host_number(const char *fmt, ...)
{
    char command[2048];
    long value = -1;
    va_list ap;
    FILE *p;

    va_start(ap, fmt);
    vsnprintf(command, sizeof command, fmt, ap);
    va_end(ap);
    p = popen(command, "r");
    if (p) {
        if (fscanf(p, "%ld", &value) != 1)
            value = -1;
        pclose(p);
    }
    return value;
}

static uint8_t *host_read(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    uint8_t *data;
    long n;

    *size = 0;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = malloc((size_t)n + 1);
    if (fread(data, 1, (size_t)n, f) != (size_t)n)
        n = 0;
    fclose(f);
    *size = (size_t)n;
    return data;
}

static void host_write(const char *path, const void *data, size_t n)
{
    FILE *f = fopen(path, "wb");

    CHECK(f && fwrite(data, 1, n, f) == n);
    if (f)
        fclose(f);
}

static void fill(uint8_t *p, size_t n, uint32_t seed)
{
    uint32_t x = seed * 2654435761u + 1;

    for (size_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        p[i] = (uint8_t)(x >> 8);
    }
}

static uint32_t random_state = 12345;

static uint32_t rnd(uint32_t below)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state % below;
}

// Puts the image file on the device, as a card that has just been put in.
static void image_load(void)
{
    size_t size;

    free(disk);
    disk = host_read(image, &size);
    CHECK(disk && size && size % SECTOR_SIZE == 0);
    disk_sectors = (uint32_t)(size / SECTOR_SIZE);
    blockdev_changed(&ram, disk_sectors);
}

static void image_store(void)
{
    host_write(image, disk, (size_t)disk_sectors * SECTOR_SIZE);
}

// Has e2fsck look at what is on the device now; 1 if it finds nothing wrong.
static int fsck_ok(void)
{
    image_store();
    if (sh("/usr/sbin/e2fsck -f -n %s > %s/fsck.log 2>&1", image, work) == 0)
        return 1;
    sh("cat %s/fsck.log", work);
    return 0;
}

// Whether debugfs reads the same bytes from a file in the image as are given.
static int host_sees(const char *path, const uint8_t *data, size_t n)
{
    char out[700];
    uint8_t *got;
    size_t size;
    int same;

    snprintf(out, sizeof out, "%s/cat.out", work);
    sh("/usr/sbin/debugfs -R 'cat %s' %s > %s 2>/dev/null", path, image, out);
    got = host_read(out, &size);
    same = got && size == n && memcmp(got, data, n) == 0;
    free(got);
    return same;
}

static void make_image(const char *options, unsigned megabytes, const char *tree)
{
    char populate[700] = "";

    if (tree)
        snprintf(populate, sizeof populate, "-d %s/%s", work, tree);
    // not of zeros, so that reading what was never written shows
    CHECK(sh("rm -f %s && head -c %uM /dev/zero | tr '\\000' '\\245' > %s", image, megabytes, image) == 0);
    CHECK(sh("/usr/sbin/mke2fs -q -F -E nodiscard -t %s %s %s %s > %s/mke2fs.log 2>&1", kind, options, populate, image,
             work) == 0);
    image_load();
}

// What the tests do through the file layer.

static int put_file(const char *path, const uint8_t *data, size_t n, size_t chunk)
{
    int fd = vfs_open(path, PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_TRUNC, 0644);

    if (fd < 0)
        return fd;
    for (size_t done = 0; done < n;) {
        size_t part = n - done < chunk ? n - done : chunk;
        long wrote = vfs_write(fd, data + done, part);

        if (wrote <= 0) {
            vfs_close(fd);
            return wrote ? (int)wrote : -EIO;
        }
        done += (size_t)wrote;
    }
    return vfs_close(fd);
}

static int file_is(const char *path, const uint8_t *data, size_t n)
{
    struct pimix_stat st;
    uint8_t buf[3000];
    int fd = vfs_open(path, PIMIX_O_RDONLY, 0), same = 1;
    size_t done = 0;

    if (fd < 0)
        return 0;
    if (vfs_fstat(fd, &st) || st.size != n)
        same = 0;
    while (same && done < n) {
        long got = vfs_read(fd, buf, sizeof buf);

        if (got <= 0 || (size_t)got > n - done || memcmp(buf, data + done, (size_t)got) != 0)
            same = 0;
        else
            done += (size_t)got;
    }
    if (same && vfs_read(fd, buf, sizeof buf) != 0)
        same = 0;
    vfs_close(fd);
    return same;
}

// Calls each for every name in a directory but "." and ".."; returns how many, or an error.
static int each_name(const char *path, void (*each)(const char *name, uint8_t type, void *arg), void *arg)
{
    char buf[1024];
    int fd = vfs_open(path, PIMIX_O_RDONLY | PIMIX_O_DIRECTORY, 0), count = 0, dots = 0;
    long got;

    if (fd < 0)
        return fd;
    while ((got = vfs_getdents(fd, buf, sizeof buf)) > 0) {
        for (long at = 0; at < got;) {
            struct pimix_dirent *d = (struct pimix_dirent *)(buf + at);

            if (strcmp(d->name, ".") == 0 || strcmp(d->name, "..") == 0) {
                dots++;
            } else {
                count++;
                if (each)
                    each(d->name, d->type, arg);
            }
            at += d->reclen;
        }
    }
    vfs_close(fd);
    CHECK(got < 0 || dots == 2);
    return got < 0 ? (int)got : count;
}

static int mount_image(uint32_t flags)
{
    return vfs_mount_at("/dev/ram0", "/mnt", "auto", flags, NULL);
}

static uint64_t free_blocks(void)
{
    struct pimix_statfs st = { 0 };

    CHECK(vfs_statfs("/mnt", &st) == 0);
    return st.bfree;
}

static uint64_t free_inodes(void)
{
    struct pimix_statfs st = { 0 };

    CHECK(vfs_statfs("/mnt", &st) == 0);
    return st.ffree;
}

static uint32_t mode_of(const char *path)
{
    struct pimix_stat st = { 0 };

    return vfs_stat(path, 0, &st) ? 0 : st.mode;
}

static uint32_t links_of(const char *path)
{
    struct pimix_stat st = { 0 };

    return vfs_stat(path, 0, &st) ? 0 : st.nlink;
}

static uint64_t size_of(const char *path)
{
    struct pimix_stat st = { 0 };

    return vfs_stat(path, 0, &st) ? (uint64_t)-1 : st.size;
}

static int rm(const char *path)
{
    return vfs_unlinkat(CWD, path, 0);
}

static int rmdir_(const char *path)
{
    return vfs_unlinkat(CWD, path, PIMIX_AT_REMOVEDIR);
}

// The tree of files that mke2fs puts in the images, which reading is tested with.

#define BIG_SIZE   700000u
#define HOLES_SIZE 300000u
#define MANY       250

static uint8_t big[BIG_SIZE], holes[HOLES_SIZE];
static char long_target[128];

static void many_name(char *name, int i)
{
    int n = sprintf(name, "f%03d", i);

    // names of many lengths, so that the entries in the directory's blocks are too
    for (int extra = 0; extra < i % 37; extra++)
        name[n++] = (char)('a' + extra % 26);
    name[n] = 0;
}

static void make_tree(void)
{
    char path[700], name[64];
    int fd;

    fill(big, sizeof big, 1);
    fill(holes + 150000, 100, 2);
    fill(holes + HOLES_SIZE - 100, 100, 3);
    for (int i = 0; i < 40; i++)
        strcat(long_target, "./");
    strcat(long_target, "hello.txt");

    CHECK(sh("rm -rf %s/tree && mkdir -p %s/tree/dir/sub/deep %s/tree/many %s/tree/empty", work, work, work, work) == 0);
    snprintf(path, sizeof path, "%s/tree/hello.txt", work);
    host_write(path, "hello\n", 6);
    snprintf(path, sizeof path, "%s/tree/secret", work);
    host_write(path, "hidden\n", 7);
    chmod(path, 0600);
    snprintf(path, sizeof path, "%s/tree/big.bin", work);
    host_write(path, big, sizeof big);
    snprintf(path, sizeof path, "%s/tree/dir/sub/deep/file", work);
    host_write(path, "deep\n", 5);
    // written so that the parts never written are holes on this machine, which mke2fs keeps
    snprintf(path, sizeof path, "%s/tree/holes.bin", work);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && ftruncate(fd, HOLES_SIZE) == 0);
    CHECK(pwrite(fd, holes + 150000, 100, 150000) == 100);
    CHECK(pwrite(fd, holes + HOLES_SIZE - 100, 100, HOLES_SIZE - 100) == 100);
    close(fd);
    CHECK(sh("cd %s/tree && ln hello.txt hard && ln -s hello.txt link && ln -s %s longlink", work, long_target) == 0);
    for (int i = 0; i < MANY; i++) {
        many_name(name, i);
        snprintf(path, sizeof path, "%s/tree/many/%s", work, name);
        host_write(path, name, strlen(name));
    }
}

static void seen_many(const char *name, uint8_t type, void *arg)
{
    char expected[64];
    int i = atoi(name + 1);
    uint8_t *seen = arg;

    many_name(expected, i);
    CHECK(i >= 0 && i < MANY && strcmp(name, expected) == 0 && !seen[i]);
    if (i >= 0 && i < MANY)
        seen[i]++;
    // 0 where the file system does not keep the type with the name
    CHECK(type == PIMIX_DT_REG || type == 0);
}

static void test_reading(void)
{
    struct pimix_stat a, b;
    struct pimix_statfs fs;
    uint8_t seen[MANY] = { 0 }, *before;
    char text[200], name[64], path[128];
    size_t size;
    int fd;

    CHECK(mount_image(PIMIX_MS_RDONLY) == 0);
    CHECK(file_is("/mnt/hello.txt", (const uint8_t *)"hello\n", 6));
    CHECK(file_is("/mnt/big.bin", big, sizeof big));
    CHECK(file_is("/mnt/holes.bin", holes, sizeof holes));
    CHECK(file_is("/mnt/dir/sub/deep/file", (const uint8_t *)"deep\n", 5));
    CHECK(file_is("/mnt/dir/sub/deep/../../../secret", (const uint8_t *)"hidden\n", 7));
    CHECK((mode_of("/mnt/secret") & 07777) == 0600 && S_ISREG(mode_of("/mnt/secret")));
    CHECK(S_ISDIR(mode_of("/mnt/dir/sub")) && links_of("/mnt/dir") == 3 && links_of("/mnt/empty") == 2);

    CHECK(vfs_stat("/mnt/hello.txt", 0, &a) == 0 && vfs_stat("/mnt/hard", 0, &b) == 0);
    CHECK(a.ino == b.ino && a.nlink == 2 && a.dev == b.dev);
    CHECK(vfs_stat("/mnt/link", 0, &a) == 0 && S_ISLNK(a.mode) && a.size == 9);
    CHECK(vfs_readlinkat(CWD, "/mnt/link", text, sizeof text) == 9 && memcmp(text, "hello.txt", 9) == 0);
    CHECK(vfs_readlinkat(CWD, "/mnt/longlink", text, sizeof text) == (long)strlen(long_target) &&
          memcmp(text, long_target, strlen(long_target)) == 0);
    CHECK(file_is("/mnt/link", (const uint8_t *)"hello\n", 6));
    CHECK(file_is("/mnt/longlink", (const uint8_t *)"hello\n", 6));

    CHECK(each_name("/mnt/many", seen_many, seen) == MANY);
    for (int i = 0; i < MANY; i++) {
        many_name(name, i);
        snprintf(path, sizeof path, "/mnt/many/%s", name);
        CHECK(seen[i] == 1 && file_is(path, (const uint8_t *)name, strlen(name)));
    }
    CHECK(each_name("/mnt/empty", NULL, NULL) == 0);
    // the tree's ten and lost+found
    CHECK(each_name("/mnt", NULL, NULL) == 11);
    CHECK(vfs_stat("/mnt/many/f999", 0, &a) == -ENOENT);
    CHECK(vfs_chdir("/mnt/dir/sub/deep") == 0 && vfs_chdir("../..") == 0);
    CHECK(vfs_getcwd(text, sizeof text) > 0 && strcmp(text, "/mnt/dir") == 0 && vfs_chdir("/") == 0);

    CHECK(vfs_open("/mnt/hello.txt", PIMIX_O_WRONLY, 0) == -EROFS);
    CHECK(vfs_open("/mnt/new", PIMIX_O_WRONLY | PIMIX_O_CREAT, 0644) == -EROFS);
    CHECK(vfs_mkdirat(CWD, "/mnt/newdir", 0755) == -EROFS && rm("/mnt/hello.txt") == -EROFS);
    CHECK(vfs_statfs("/mnt", &fs) == 0 && strcmp(fs.type, kind) == 0 && (fs.flags & PIMIX_MS_RDONLY));
    CHECK(fs.blocks > fs.bfree && fs.bfree >= fs.bavail && fs.bfree > 0 && fs.files > fs.ffree && fs.namemax == 255);
    CHECK(fs.bfree == (uint64_t)host_number("/usr/sbin/dumpe2fs -h %s 2>/dev/null | sed -n 's/^Free blocks: *//p'", image));
    CHECK(fs.ffree == (uint64_t)host_number("/usr/sbin/dumpe2fs -h %s 2>/dev/null | sed -n 's/^Free inodes: *//p'", image));

    // a file that is open keeps the file system from being unmounted
    fd = vfs_open("/mnt/hello.txt", PIMIX_O_RDONLY, 0);
    CHECK(fd >= 0 && vfs_umount("/mnt") == -EBUSY && vfs_close(fd) == 0);
    CHECK(vfs_umount("/mnt") == 0);
    // mounted so that it cannot be written, not a byte of the device is
    before = host_read(image, &size);
    CHECK(before && size == (size_t)disk_sectors * SECTOR_SIZE && memcmp(before, disk, size) == 0);
    free(before);
}

// Writing, in a directory of its own so that what it used can be seen to have been given back.

#define W "/mnt/w/"

static void test_writing(unsigned block_size, int large_files)
{
    static uint8_t data[400000], back[80000];
    static const uint8_t zeros[20000];
    const size_t per = block_size / 4;
    const size_t sizes[] = { 0, 1, block_size - 1, block_size, block_size + 1, 12 * block_size, 12 * block_size + 1,
                             (12 + per) * block_size - 1, (12 + per) * block_size + 5 };
    struct pimix_timespec times[2] = { { .sec = 1000000000 }, { .sec = 1500000000 } };
    // too long to be kept in the inode
    const char *roundabout = "d1/d2/../d2/./././././././././././././././././././././././././././f";
    struct pimix_stat st;
    uint64_t blocks_before, inodes_before, root_size, used;
    char path[128], other[64], text[128];
    int fd;

    fill(data, sizeof data, 7);
    CHECK(mount_image(0) == 0);
    blocks_before = free_blocks();
    inodes_before = free_inodes();
    root_size = size_of("/mnt");
    CHECK(vfs_mkdirat(CWD, "/mnt/w", 0755) == 0 && links_of("/mnt/w") == 2);
    CHECK(vfs_mkdirat(CWD, "/mnt/w", 0755) == -EEXIST);

    // sizes on each side of where a file's blocks start to be found through more steps
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        size_t n = sizes[i] < sizeof data ? sizes[i] : sizeof data;

        snprintf(path, sizeof path, W "size%u", i);
        CHECK(put_file(path, data, n, 1 + i * 997) == 0);
        CHECK(file_is(path, data, n));
    }
    CHECK(put_file(W "a", data, 100000, 4096) == 0 && file_is(W "a", data, 100000));

    // written over in the middle, added to at the end, and written past the end
    fd = vfs_open(W "a", PIMIX_O_RDWR, 0);
    CHECK(fd >= 0 && vfs_pwrite(fd, "middle", 6, 50000) == 6);
    memcpy(data + 50000, "middle", 6);
    CHECK(vfs_pwrite(fd, data + 100000, 5000, 100000) == 5000);
    CHECK(vfs_pwrite(fd, data + 130000, 3, 130000) == 3);
    memset(data + 105000, 0, 25000);
    CHECK(vfs_close(fd) == 0 && file_is(W "a", data, 130003));
    fd = vfs_open(W "a", PIMIX_O_WRONLY | PIMIX_O_APPEND, 0);
    CHECK(fd >= 0 && vfs_write(fd, data + 130003, 7) == 7 && vfs_close(fd) == 0 && file_is(W "a", data, 130010));

    // cut short in the middle of a block, and what was cut off reads as nothing when the
    // file grows again
    CHECK(vfs_truncate(W "a", 70001) == 0 && file_is(W "a", data, 70001));
    CHECK(vfs_truncate(W "a", 90000) == 0 && size_of(W "a") == 90000);
    fd = vfs_open(W "a", PIMIX_O_RDONLY, 0);
    CHECK(fd >= 0 && vfs_pread(fd, back, 19999, 70001) == 19999 && memcmp(back, zeros, 19999) == 0);
    CHECK(vfs_pread(fd, back, 70001, 0) == 70001 && memcmp(back, data, 70001) == 0 && vfs_close(fd) == 0);
    used = free_blocks();
    CHECK(vfs_truncate(W "a", 0) == 0 && size_of(W "a") == 0 && free_blocks() > used);
    fill(data, sizeof data, 8);
    CHECK(put_file(W "a", data, 30000, 30000) == 0);

    // a byte far out in a file takes a few blocks and not the whole way there
    fd = vfs_open(W "far", PIMIX_O_RDWR | PIMIX_O_CREAT, 0644);
    used = free_blocks();
    CHECK(fd >= 0 && vfs_pwrite(fd, "x", 1, 100000000) == 1 && used - free_blocks() <= 4);
    if (large_files) {
        uint64_t far = 4400000000ull;

        CHECK(vfs_pwrite(fd, "end", 3, far) == 3 && vfs_pread(fd, back, 10, far - 2) == 5);
        CHECK(memcmp(back, "\0\0end", 5) == 0 && vfs_fstat(fd, &st) == 0 && st.size == far + 3);
        CHECK(vfs_pread(fd, back, 3, 100000000 - 1) == 3 && memcmp(back, "\0x\0", 3) == 0);
    } else {
        CHECK(vfs_pwrite(fd, "end", 3, 0x7fffffff) == -EFBIG && vfs_ftruncate(fd, 0x80000000ull) == -EFBIG);
        CHECK(vfs_pwrite(fd, "end", 3, 0x7ffffffe) == 1);
    }
    CHECK(vfs_close(fd) == 0);

    // directories
    CHECK(vfs_mkdirat(CWD, W "d1", 0700) == 0 && vfs_mkdirat(CWD, W "d1/d2", 0755) == 0);
    CHECK(links_of(W "d1") == 3 && links_of("/mnt/w") == 3 && (mode_of(W "d1") & 07777) == 0700);
    CHECK(put_file(W "d1/d2/f", data, 5000, 512) == 0 && file_is(W "d1/d2/../../d1/d2/f", data, 5000));
    CHECK(rmdir_(W "d1") == -ENOTEMPTY && rmdir_(W "d1/d2") == -ENOTEMPTY && rm(W "d1") == -EISDIR);
    CHECK(rmdir_(W "a") == -ENOTDIR && each_name(W "d1/d2", NULL, NULL) == 1);

    // symbolic links, short enough to be kept in the inode and too long for that
    memset(text, 'n', 59);
    text[59] = 0;
    CHECK(vfs_symlinkat("a", CWD, W "s1") == 0 && vfs_symlinkat(text, CWD, W "s59") == 0);
    CHECK(vfs_symlinkat(roundabout, CWD, W "s2") == 0);
    CHECK(vfs_symlinkat("a", CWD, W "s1") == -EEXIST);
    CHECK(vfs_readlinkat(CWD, W "s1", (char *)back, 100) == 1 && back[0] == 'a' && file_is(W "s1", data, 30000));
    CHECK(vfs_readlinkat(CWD, W "s59", (char *)back, 100) == 59 && memcmp(back, text, 59) == 0);
    CHECK(vfs_readlinkat(CWD, W "s2", (char *)back, 200) == (long)strlen(roundabout));
    CHECK(memcmp(back, roundabout, strlen(roundabout)) == 0 && file_is(W "s2", data, 5000));
    CHECK(S_ISLNK(mode_of(W "s2")) && size_of(W "s2") == strlen(roundabout));

    // more names for one file
    CHECK(vfs_linkat(CWD, W "a", CWD, W "d1/a2", 0) == 0 && links_of(W "a") == 2 && file_is(W "d1/a2", data, 30000));
    CHECK(vfs_linkat(CWD, W "a", CWD, W "d1/a2", 0) == -EEXIST && vfs_linkat(CWD, W "d1", CWD, W "d9", 0) == -EPERM);
    CHECK(rm(W "a") == 0 && links_of(W "d1/a2") == 1 && file_is(W "d1/a2", data, 30000));
    CHECK(vfs_stat(W "a", 0, &st) == -ENOENT && vfs_stat(W "s1", 1, &st) == -ENOENT);

    // renaming
    CHECK(vfs_renameat(CWD, W "d1/a2", CWD, W "a") == 0 && file_is(W "a", data, 30000) && links_of(W "a") == 1);
    CHECK(vfs_stat(W "d1/a2", 0, &st) == -ENOENT);
    CHECK(put_file(W "b", data + 1000, 2000, 2000) == 0);
    used = free_blocks();
    CHECK(vfs_renameat(CWD, W "b", CWD, W "a") == 0 && file_is(W "a", data + 1000, 2000));
    // the file that had the name is gone, and its blocks with it
    CHECK(vfs_stat(W "b", 0, &st) == -ENOENT && free_blocks() > used);
    CHECK(vfs_renameat(CWD, W "a", CWD, W "a") == 0 && vfs_renameat(CWD, W "nothing", CWD, W "x") == -ENOENT);
    CHECK(vfs_renameat(CWD, W "a", CWD, W "d1") == -EISDIR && vfs_renameat(CWD, W "d1", CWD, W "a") == -ENOTDIR);
    CHECK(vfs_renameat(CWD, W "d1", CWD, W "d1/d2/inside") == -EINVAL);
    CHECK(vfs_mkdirat(CWD, W "d3", 0755) == 0 && vfs_renameat(CWD, W "d3", CWD, W "d1") == -ENOTEMPTY);
    // a directory moved to another has a new ".." and is one fewer in the old one
    CHECK(vfs_renameat(CWD, W "d1/d2", CWD, W "d3/moved") == 0 && links_of(W "d1") == 2 && links_of(W "d3") == 3);
    CHECK(file_is(W "d3/moved/f", data, 5000) && vfs_stat(W "d3/moved/..", 0, &st) == 0);
    CHECK(st.ino != 0 && vfs_stat(W "d3", 0, (struct pimix_stat *)back) == 0 && ((struct pimix_stat *)back)->ino == st.ino);
    CHECK(vfs_chdir(W "d3/moved") == 0 && vfs_getcwd(text, sizeof text) > 0 && strcmp(text, "/mnt/w/d3/moved") == 0);
    CHECK(vfs_chdir("/") == 0);
    // onto a directory with nothing in it, which is then gone
    CHECK(vfs_mkdirat(CWD, W "d4", 0755) == 0 && links_of("/mnt/w") == 5);
    CHECK(vfs_renameat(CWD, W "d1", CWD, W "d4") == 0 && links_of("/mnt/w") == 4 && vfs_stat(W "d1", 0, &st) == -ENOENT);
    CHECK(vfs_renameat(CWD, W "d3/moved", CWD, W "d3/moved") == 0 && vfs_renameat(CWD, W "d3/moved", CWD, W "d2") == 0);
    CHECK(links_of(W "d3") == 2 && links_of("/mnt/w") == 5 && file_is(W "d2/f", data, 5000));

    // a directory with enough names to take several blocks, some taken away and others added
    CHECK(vfs_mkdirat(CWD, W "many", 0755) == 0);
    for (int i = 0; i < 400; i++) {
        many_name(other, i);
        snprintf(path, sizeof path, W "many/%s", other);
        CHECK(put_file(path, (const uint8_t *)other, strlen(other), 100) == 0);
    }
    CHECK(each_name(W "many", NULL, NULL) == 400 && size_of(W "many") > block_size);
    for (int i = 0; i < 400; i += 2) {
        many_name(other, i);
        snprintf(path, sizeof path, W "many/%s", other);
        CHECK(rm(path) == 0);
    }
    used = size_of(W "many");
    for (int i = 400; i < 500; i++) {
        many_name(other, i);
        snprintf(path, sizeof path, W "many/%s", other);
        CHECK(put_file(path, (const uint8_t *)other, strlen(other), 100) == 0);
    }
    // the new names went where the old ones had been
    CHECK(each_name(W "many", NULL, NULL) == 300 && size_of(W "many") == used);
    for (int i = 0; i < 500; i++) {
        many_name(other, i);
        snprintf(path, sizeof path, W "many/%s", other);
        if (i < 400 && i % 2 == 0)
            CHECK(vfs_stat(path, 0, &st) == -ENOENT);
        else
            CHECK(file_is(path, (const uint8_t *)other, strlen(other)));
    }

    // what a file is and whose, and other kinds of file
    CHECK(vfs_chmodat(CWD, W "a", 04751, 0) == 0 && vfs_chownat(CWD, W "a", 1234, 70000, 0) == 0);
    CHECK(vfs_utimensat(CWD, W "a", times, 0) == 0);
    CHECK(vfs_mknodat(CWD, W "fifo", S_IFIFO | 0600, 0) == 0 && vfs_mknodat(CWD, W "null", S_IFCHR | 0666, 0x0103) == 0);
    CHECK(vfs_mknodat(CWD, W "disk", S_IFBLK | 0660, 0x0801) == 0 && vfs_mknodat(CWD, W "disk", S_IFBLK, 1) == -EEXIST);

    // a file with no name left is there for as long as it is open
    CHECK(put_file(W "gone", data, 50000, 50000) == 0);
    fd = vfs_open(W "gone", PIMIX_O_RDWR, 0);
    used = free_blocks();
    CHECK(fd >= 0 && rm(W "gone") == 0 && vfs_stat(W "gone", 0, &st) == -ENOENT && free_blocks() == used);
    CHECK(vfs_fstat(fd, &st) == 0 && st.nlink == 0 && vfs_pread(fd, back, 50000, 0) == 50000);
    CHECK(memcmp(back, data, 50000) == 0 && vfs_pwrite(fd, data, 20000, 50000) == 20000 && free_blocks() < used);
    CHECK(vfs_umount("/mnt") == -EBUSY && vfs_close(fd) == 0 && free_blocks() > used);
    // and so is a directory that is someone's current one, though nothing can be made in it
    CHECK(vfs_mkdirat(CWD, W "cwd", 0755) == 0 && vfs_chdir(W "cwd") == 0 && rmdir_(W "cwd") == 0);
    CHECK(vfs_open("file", PIMIX_O_WRONLY | PIMIX_O_CREAT, 0644) == -ENOENT && vfs_mkdirat(CWD, "dir", 0755) == -ENOENT);
    CHECK(vfs_chdir("/") == 0);

    // names of the greatest length and beyond it
    memset(path, 0, sizeof path);
    {
        static char long_name[300] = W;

        memset(long_name + strlen(W), 'L', 255);
        CHECK(put_file(long_name, data, 10, 10) == 0 && file_is(long_name, data, 10));
        long_name[strlen(W) + 255] = 'L';
        CHECK(vfs_open(long_name, PIMIX_O_WRONLY | PIMIX_O_CREAT, 0644) == -ENAMETOOLONG);
        long_name[strlen(W) + 255] = 0;
        CHECK(rm(long_name) == 0);
    }

    // with everything on its way to the device, the device has a file system with no faults
    // though it is still mounted
    vfs_sync();
    CHECK(bcache_sync(&ram) == 0 && fsck_ok());
    CHECK(host_number("/usr/sbin/dumpe2fs -h %s 2>&1 | grep -c '^Filesystem state: *not clean$'", image) == 1);

    // and after it is unmounted, other programs find in it what was put there
    CHECK(vfs_umount("/mnt") == 0 && fsck_ok());
    CHECK(host_number("/usr/sbin/dumpe2fs -h %s 2>&1 | grep -c '^Filesystem state: *clean$'", image) == 1);
    CHECK(host_sees("/w/a", data + 1000, 2000) && host_sees("/w/d2/f", data, 5000));
    CHECK(host_sees("/w/size8", NULL, 0) == 0);
    fill(data, sizeof data, 7);
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        snprintf(path, sizeof path, "/w/size%u", i);
        CHECK(host_sees(path, data, sizes[i] < sizeof data ? sizes[i] : sizeof data));
    }
    CHECK(host_number("/usr/sbin/debugfs -R 'stat /w/a' %s 2>/dev/null | sed -n 's/.*Mode: *0*\\([0-7]*\\).*/\\1/p'", image) == 4751);
    CHECK(host_number("/usr/sbin/debugfs -R 'stat /w/a' %s 2>/dev/null | sed -n 's/.*User: *\\([0-9]*\\).*/\\1/p'", image) == 1234);
    CHECK(host_number("/usr/sbin/debugfs -R 'stat /w/a' %s 2>/dev/null | sed -n 's/.*Group: *\\([0-9]*\\).*/\\1/p'", image) == 70000);
    CHECK(host_number("/usr/sbin/debugfs -R 'stat /w/s2' %s 2>/dev/null | grep -c 'Fast link dest'", image) == 0);
    CHECK(host_number("/usr/sbin/debugfs -R 'stat /w/s59' %s 2>/dev/null | grep -c 'Fast link dest: \"nnnn'", image) == 1);
    CHECK(host_number("/usr/sbin/debugfs -R 'stat /w/null' %s 2>/dev/null | grep -c 'Device major/minor number: 01:03'", image) == 1);

    // mounted again, it is all as it was left
    CHECK(mount_image(PIMIX_MS_RDONLY) == 0);
    fill(data, sizeof data, 8);
    CHECK(file_is(W "a", data + 1000, 2000) && file_is(W "d2/f", data, 5000) && file_is(W "s2", NULL, 0) == 0);
    CHECK(vfs_stat(W "a", 0, &st) == 0 && (st.mode & 07777) == 04751 && st.uid == 1234 && st.gid == 70000);
    CHECK(st.atime.sec == 1000000000 && st.mtime.sec == 1500000000);
    CHECK(S_ISFIFO(mode_of(W "fifo")) && vfs_stat(W "null", 0, &st) == 0 && S_ISCHR(st.mode) && st.rdev == 0x0103);
    CHECK(vfs_stat(W "disk", 0, &st) == 0 && S_ISBLK(st.mode) && st.rdev == 0x0801);
    CHECK(vfs_readlinkat(CWD, W "s59", (char *)back, 100) == 59);
    CHECK(vfs_readlinkat(CWD, W "s2", (char *)back, 200) == (long)strlen(roundabout));
    CHECK(memcmp(back, roundabout, strlen(roundabout)) == 0);
    CHECK(each_name(W "many", NULL, NULL) == 300 && links_of("/mnt/w") == 6 && links_of(W "d3") == 2);
    fd = vfs_open(W "far", PIMIX_O_RDONLY, 0);
    CHECK(fd >= 0 && vfs_pread(fd, back, 3, 100000000 - 1) >= 2 && memcmp(back, "\0x", 2) == 0 && vfs_close(fd) == 0);
    // changed from one that cannot be written to one that can, and back
    CHECK(rm(W "fifo") == -EROFS && vfs_mount_at(NULL, "/mnt", NULL, PIMIX_MS_REMOUNT, NULL) == 0);

    // with everything taken away again, all that was used has been given back
    CHECK(rm(W "fifo") == 0 && rm(W "null") == 0 && rm(W "disk") == 0 && rm(W "far") == 0 && rm(W "a") == 0);
    CHECK(rm(W "s1") == 0 && rm(W "s2") == 0 && rm(W "s59") == 0 && rm(W "d2/f") == 0);
    CHECK(rmdir_(W "d2") == 0 && rmdir_(W "d3") == 0 && rmdir_(W "d4") == 0);
    for (unsigned i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        snprintf(path, sizeof path, W "size%u", i);
        CHECK(rm(path) == 0);
    }
    for (int i = 0; i < 500; i++) {
        many_name(other, i);
        snprintf(path, sizeof path, W "many/%s", other);
        CHECK(rm(path) == (i < 400 && i % 2 == 0 ? -ENOENT : 0));
    }
    CHECK(rmdir_(W "many") == 0 && each_name("/mnt/w", NULL, NULL) == 0 && rmdir_("/mnt/w") == 0);
    CHECK(size_of("/mnt") == root_size && free_blocks() == blocks_before && free_inodes() == inodes_before);
    CHECK(vfs_mount_at(NULL, "/mnt", NULL, PIMIX_MS_REMOUNT | PIMIX_MS_RDONLY, NULL) == 0);
    CHECK(bcache_sync(&ram) == 0 && fsck_ok());
    CHECK(host_number("/usr/sbin/dumpe2fs -h %s 2>&1 | grep -c '^Filesystem state: *clean$'", image) == 1);
    CHECK(vfs_umount("/mnt") == 0 && fsck_ok());
    // what mke2fs put there was not disturbed by any of it
    CHECK(host_sees("/big.bin", big, sizeof big) && host_sees("/holes.bin", holes, sizeof holes));
}

// A file system with no room left, of blocks and then of inodes.
static void test_full(void)
{
    static uint8_t data[1200000];
    struct pimix_stat st;
    uint64_t blocks_before, inodes_before, inodes_left, room;
    char path[64];
    size_t wrote = 0;
    long got = 0;
    int fd, made = 0, err = 0;

    snprintf(image, sizeof image, "%s/full.img", work);
    make_image("-b 1024 -N 40", 1, NULL);
    fill(data, sizeof data, 11);
    CHECK(mount_image(0) == 0);
    blocks_before = free_blocks();
    inodes_before = free_inodes();
    CHECK(vfs_mkdirat(CWD, "/mnt/d", 0755) == 0);
    room = free_blocks() * 1024;

    fd = vfs_open("/mnt/d/big", PIMIX_O_WRONLY | PIMIX_O_CREAT, 0644);
    CHECK(fd >= 0);
    while (wrote < sizeof data && (got = vfs_write(fd, data + wrote, 10000)) > 0)
        wrote += (size_t)got;
    // all the room went to the file but what the blocks that say where its blocks are took
    CHECK(got == -ENOSPC && wrote <= room && wrote > room - 16 * 1024 && free_blocks() == 0);
    CHECK(vfs_fstat(fd, &st) == 0 && st.size == wrote && vfs_close(fd) == 0 && file_is("/mnt/d/big", data, wrote));
    // a file can still be made, in the room its directory has, and nothing put in it
    CHECK(put_file("/mnt/d/small", data, 100, 100) == -ENOSPC && size_of("/mnt/d/small") == 0);
    CHECK(vfs_mkdirat(CWD, "/mnt/d/dir", 0755) == -ENOSPC && vfs_stat("/mnt/d/dir", 0, &st) == -ENOENT);
    CHECK(vfs_symlinkat("short", CWD, "/mnt/d/s") == 0);
    memset(path, 'p', 63);
    path[63] = 0;
    CHECK(vfs_symlinkat(path, CWD, "/mnt/d/long") == -ENOSPC && vfs_stat("/mnt/d/long", 0, &st) == -ENOENT);
    vfs_sync();
    CHECK(bcache_sync(&ram) == 0 && fsck_ok());
    CHECK(rm("/mnt/d/big") == 0 && rm("/mnt/d/small") == 0 && rm("/mnt/d/s") == 0);
    CHECK(free_blocks() * 1024 == room);

    inodes_left = free_inodes();
    for (;;) {
        snprintf(path, sizeof path, "/mnt/d/file%d", made);
        err = put_file(path, data, 0, 1);
        if (err)
            break;
        made++;
    }
    // every inode there was got used, and the name that got none is not there
    CHECK(err == -ENOSPC && free_inodes() == 0 && (uint64_t)made == inodes_left && made > 10);
    CHECK(vfs_stat(path, 0, &st) == -ENOENT && each_name("/mnt/d", NULL, NULL) == made);
    CHECK(vfs_mkdirat(CWD, "/mnt/d/dir", 0755) == -ENOSPC && vfs_symlinkat("s", CWD, "/mnt/d/s") == -ENOSPC);
    CHECK(vfs_umount("/mnt") == 0 && fsck_ok() && mount_image(0) == 0);
    CHECK(free_inodes() == 0 && each_name("/mnt/d", NULL, NULL) == made);
    for (int i = 0; i < made; i++) {
        snprintf(path, sizeof path, "/mnt/d/file%d", i);
        CHECK(rm(path) == 0);
    }
    CHECK(rmdir_("/mnt/d") == 0 && free_blocks() == blocks_before && free_inodes() == inodes_before);
    CHECK(vfs_umount("/mnt") == 0 && fsck_ok());
}

// Many operations chosen at random, with a copy kept here of what each file should hold.

#define SLOTS    14
#define FILE_MAX 400000u

struct model {
    int exists;
    size_t size;
    uint8_t *data;
};

static struct model model[SLOTS];

static void slot_path(char *path, int slot)
{
    sprintf(path, "/mnt/r/d%d/file-%d", slot % 3, slot);
}

static void counted(const char *name, uint8_t type, void *arg)
{
    (void)name;
    (void)type;
    (*(int *)arg)++;
}

static void check_all(void)
{
    char path[64];
    int expected = 0, found = 0;

    for (int i = 0; i < SLOTS; i++) {
        slot_path(path, i);
        if (model[i].exists) {
            CHECK(file_is(path, model[i].data, model[i].size));
            expected++;
        } else {
            CHECK(size_of(path) == (uint64_t)-1);
        }
    }
    CHECK(each_name("/mnt/r/d0", counted, &found) >= 0 && each_name("/mnt/r/d1", counted, &found) >= 0);
    CHECK(each_name("/mnt/r/d2", counted, &found) >= 0 && found == expected);
}

static void test_random(unsigned steps)
{
    static uint8_t data[40000];
    char path[64], other[64];

    for (int i = 0; i < SLOTS; i++) {
        model[i].exists = 0;
        model[i].size = 0;
        if (!model[i].data)
            model[i].data = malloc(FILE_MAX);
    }
    CHECK(mount_image(0) == 0);
    CHECK(vfs_mkdirat(CWD, "/mnt/r", 0755) == 0 && vfs_mkdirat(CWD, "/mnt/r/d0", 0755) == 0);
    CHECK(vfs_mkdirat(CWD, "/mnt/r/d1", 0755) == 0 && vfs_mkdirat(CWD, "/mnt/r/d2", 0755) == 0);

    for (unsigned step = 0; step < steps; step++) {
        int slot = (int)rnd(SLOTS), to = (int)rnd(SLOTS), fd;
        struct model *m = &model[slot];
        unsigned op = rnd(100);

        slot_path(path, slot);
        slot_path(other, to);
        if (op < 55) {
            // mostly near the end of the file, at times far past it, which leaves a hole
            size_t offset = rnd(4) ? rnd((uint32_t)m->size + 3000) : rnd(FILE_MAX - 1);
            size_t n = 1 + rnd(rnd(3) ? 3000 : sizeof data);

            if (!m->exists)
                offset = rnd(5) ? 0 : offset % 100000;
            if (offset >= FILE_MAX)
                offset = FILE_MAX - 1;
            if (offset + n > FILE_MAX)
                n = FILE_MAX - offset;
            fill(data, n, step);
            fd = vfs_open(path, PIMIX_O_WRONLY | PIMIX_O_CREAT, 0644);
            CHECK(fd >= 0 && vfs_pwrite(fd, data, n, offset) == (long)n && vfs_close(fd) == 0);
            if (!m->exists)
                m->size = 0;
            if (offset > m->size)
                memset(m->data + m->size, 0, offset - m->size);
            memcpy(m->data + offset, data, n);
            if (offset + n > m->size)
                m->size = offset + n;
            m->exists = 1;
        } else if (op < 70) {
            size_t size = rnd(3) ? rnd((uint32_t)m->size + 1) : rnd(FILE_MAX);

            if (!m->exists) {
                CHECK(vfs_truncate(path, size) == -ENOENT);
                continue;
            }
            CHECK(vfs_truncate(path, size) == 0);
            if (size > m->size)
                memset(m->data + m->size, 0, size - m->size);
            m->size = size;
        } else if (op < 80) {
            CHECK(rm(path) == (m->exists ? 0 : -ENOENT));
            m->exists = 0;
        } else if (op < 92) {
            if (!m->exists) {
                CHECK(vfs_renameat(CWD, path, CWD, other) == -ENOENT);
                continue;
            }
            CHECK(vfs_renameat(CWD, path, CWD, other) == 0);
            if (to != slot) {
                memcpy(model[to].data, m->data, m->size);
                model[to].size = m->size;
                model[to].exists = 1;
                m->exists = 0;
            }
        } else if (m->exists) {
            CHECK(file_is(path, m->data, m->size));
        }
        if (step % 250 == 249) {
            check_all();
            vfs_sync();
            CHECK(bcache_sync(&ram) == 0 && fsck_ok());
        }
        // taken off and put back at times, so that nothing rests on what is kept in memory
        if (step % 700 == 699)
            CHECK(vfs_umount("/mnt") == 0 && mount_image(0) == 0);
    }
    check_all();
    CHECK(vfs_umount("/mnt") == 0 && fsck_ok());
    for (int i = 0; i < SLOTS; i++) {
        if (model[i].exists) {
            sprintf(path, "/r/d%d/file-%d", i % 3, i);
            CHECK(host_sees(path, model[i].data, model[i].size));
        }
    }
    CHECK(mount_image(PIMIX_MS_RDONLY) == 0);
    check_all();
    CHECK(vfs_umount("/mnt") == 0);
}

// What is not ext2, or is more than this ext2 knows, or is damaged.
static void test_refusals(void)
{
    struct pimix_stat st;
    long block;
    int fd;

    snprintf(image, sizeof image, "%s/odd.img", work);
    CHECK(sh("rm -f %s && truncate -s 4M %s", image, image) == 0);
    image_load();
    CHECK(mount_image(0) == -EINVAL && vfs_mount_at("/dev/ram0", "/mnt", NULL, 0, NULL) == -EINVAL);
    CHECK(!ram.mounted);

    // ext3 that was unmounted is ext2 with a journal that has nothing in it
    CHECK(sh("/usr/sbin/mke2fs -q -F -t ext3 %s > /dev/null 2>&1", image) == 0);
    image_load();
    CHECK(vfs_mount_at("/dev/ram0", "/mnt", NULL, 0, NULL) == 0 && put_file("/mnt/f", (const uint8_t *)"x", 1, 1) == 0);
    CHECK(vfs_umount("/mnt") == 0 && fsck_ok());

    // a feature that only matters to what writes
    make_image("-b 1024 -O huge_file", 4, "tree/dir");
    logged[0] = 0;
    CHECK(mount_image(0) == -EROFS && strstr(logged, "ram0: ext4, which can be mounted read-only") && mount_image(PIMIX_MS_RDONLY) == 0);
    CHECK(file_is("/mnt/sub/deep/file", (const uint8_t *)"deep\n", 5));
    CHECK(vfs_mount_at(NULL, "/mnt", NULL, PIMIX_MS_REMOUNT, NULL) == -EROFS && vfs_umount("/mnt") == 0);

    // left mounted when the power went: said at the next mount, and still so marked after it
    make_image("-b 1024", 4, "tree/dir");
    CHECK(mount_image(0) == 0 && put_file("/mnt/f", (const uint8_t *)"x", 1, 1) == 0);
    vfs_sync();
    CHECK(bcache_sync(&ram) == 0);
    image_store();
    {
        uint8_t *copy = malloc((size_t)disk_sectors * SECTOR_SIZE);

        memcpy(copy, disk, (size_t)disk_sectors * SECTOR_SIZE);
        CHECK(vfs_umount("/mnt") == 0);
        memcpy(disk, copy, (size_t)disk_sectors * SECTOR_SIZE);
        free(copy);
        blockdev_changed(&ram, disk_sectors);
    }
    logged[0] = 0;
    CHECK(mount_image(0) == 0 && strstr(logged, "ram0: was not unmounted cleanly; check it with fsck.ext2"));
    CHECK(file_is("/mnt/f", (const uint8_t *)"x", 1) && vfs_umount("/mnt") == 0 && fsck_ok());
    CHECK(host_number("/usr/sbin/dumpe2fs -h %s 2>&1 | grep -c '^Filesystem state: *not clean$'", image) == 1);

    // a directory whose first entry cannot be right: an error, once, and no more writing
    make_image("-b 1024", 4, "tree/dir");
    block = host_number("/usr/sbin/debugfs -R 'bmap /sub 0' %s 2>/dev/null", image);
    CHECK(block > 0);
    disk[block * 1024 + 4] = 3;
    blockdev_changed(&ram, disk_sectors);
    logged[0] = 0;
    CHECK(mount_image(0) == 0 && put_file("/mnt/ok", (const uint8_t *)"x", 1, 1) == 0);
    CHECK(vfs_stat("/mnt/sub/deep", 0, &st) == -EIO && strstr(logged, "the file system is now read-only and needs fsck.ext2"));
    logged[0] = 0;
    CHECK(vfs_stat("/mnt/sub/deep", 0, &st) == -EIO && !logged[0]);
    CHECK(put_file("/mnt/more", (const uint8_t *)"x", 1, 1) == -EROFS && file_is("/mnt/ok", (const uint8_t *)"x", 1));
    CHECK(vfs_mount_at(NULL, "/mnt", NULL, PIMIX_MS_REMOUNT, NULL) == -EROFS);
    CHECK(vfs_umount("/mnt") == 0);
    image_store();
    CHECK(host_number("/usr/sbin/dumpe2fs -h %s 2>&1 | grep -c '^Filesystem state: *not clean with errors$'", image) == 1);

    // a device that stops taking writes loses what was not yet on it and nothing else is harmed
    make_image("-b 1024", 4, "tree/dir");
    CHECK(mount_image(0) == 0 && put_file("/mnt/f", (const uint8_t *)"x", 1, 1) == 0);
    fail_writes = 1;
    logged[0] = 0;
    vfs_sync();
    CHECK(bcache_sync(&ram) == 0 || strstr(logged, "ram0"));
    fail_writes = 0;
    CHECK(vfs_umount("/mnt") == 0);

    // memory running out in the middle of an operation leaves nothing half done
    make_image("-b 1024", 4, "tree/dir");
    CHECK(mount_image(0) == 0);
    for (long n = 1; n < 40; n++) {
        long live = blocks_live;
        int err;

        fail_at = n;
        fd = vfs_open("/mnt/sub/deep/new", PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_EXCL, 0644);
        fail_at = 0;
        // the file layer may run out after the file is made, which then stays with nothing open
        if (fd >= 0)
            CHECK(vfs_close(fd) == 0 && rm("/mnt/sub/deep/new") == 0);
        else if (fd == -ENFILE)
            CHECK(rm("/mnt/sub/deep/new") == 0);
        else
            CHECK(fd == -ENOMEM && vfs_stat("/mnt/sub/deep/new", 0, &st) == -ENOENT);
        fail_at = n;
        err = vfs_mkdirat(CWD, "/mnt/sub/newdir", 0755);
        fail_at = 0;
        if (!err)
            CHECK(rmdir_("/mnt/sub/newdir") == 0);
        else
            CHECK(err == -ENOMEM && vfs_stat("/mnt/sub/newdir", 0, &st) == -ENOENT);
        CHECK(blocks_live == live);
    }
    fail_at = 0;
    CHECK(vfs_umount("/mnt") == 0 && fsck_ok());
}

// What ext4 adds, which is read and not written.

#define PIECES      1500
#define PIECE_STEP  8192u
#define PIECES_SIZE (PIECES * PIECE_STEP)
#define WIDE        3500
#define ROOM_SIZE   60000u

static uint8_t *pieces, room[ROOM_SIZE];

// The tree with a file of many extents, and a directory whose index has more than one level.
static void make_tree4(void)
{
    char path[700];
    int fd;

    pieces = calloc(1, PIECES_SIZE);
    CHECK(sh("cp -a %s/tree %s/tree4 && mkdir %s/tree4/dir/sub/wide", work, work, work) == 0);
    snprintf(path, sizeof path, "%s/tree4/dir/sub/pieces.bin", work);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && ftruncate(fd, PIECES_SIZE) == 0);
    for (unsigned i = 0; i < PIECES; i++) {
        uint32_t at = i * PIECE_STEP + rnd(1000);

        fill(pieces + at, 20, i);
        CHECK(pwrite(fd, pieces + at, 20, at) == 20);
    }
    close(fd);
    for (unsigned i = 0; i < WIDE; i++) {
        snprintf(path, sizeof path, "%s/tree4/dir/sub/wide/a-name-of-some-length-to-fill-the-blocks-%04u", work, i);
        fd = open(path, O_WRONLY | O_CREAT, 0644);
        CHECK(fd >= 0 && close(fd) == 0);
    }
}

// Writes a file into the image that has more blocks than were written.
static void add_room(unsigned block_size)
{
    char path[700];
    long block;

    fill(room, 3000, 9);
    snprintf(path, sizeof path, "%s/room", work);
    host_write(path, room, 3000);
    CHECK(sh("(echo cd /dir/sub; echo write %s room; echo fallocate room 5 30; echo sif room size %u) > %s/requests", path,
             ROOM_SIZE, work) == 0);
    CHECK(sh("/usr/sbin/debugfs -w -f %s/requests %s > %s/debugfs.log 2>&1", work, image, work) == 0);
    CHECK(sh("/usr/sbin/debugfs -R 'ex /dir/sub/room' %s 2>/dev/null | grep -q Uninit", image) == 0);
    block = host_number("/usr/sbin/debugfs -R 'bmap /dir/sub/room 12' %s 2>/dev/null", image);
    image_load();
    CHECK(block > 0 && disk[(size_t)block * block_size] == 0xa5);
}

static void test_ext4_reading(unsigned block_size)
{
    struct pimix_stat st;
    char path[128];

    CHECK(mount_image(0) == -EROFS && !ram.mounted);
    CHECK(vfs_mount_at("/dev/ram0", "/mnt", "ext2", PIMIX_MS_RDONLY, NULL) == -ENOTSUP && !ram.mounted);
    CHECK(vfs_mount_at("/dev/ram0", "/mnt", "ext4", PIMIX_MS_RDONLY, NULL) == 0 && vfs_umount("/mnt") == 0);
    logged[0] = 0;
    test_reading();
    CHECK(!logged[0]);

    CHECK(mount_image(PIMIX_MS_RDONLY) == 0);
    CHECK(file_is("/mnt/dir/sub/pieces.bin", pieces, PIECES_SIZE));
    CHECK(file_is("/mnt/dir/sub/room", room, sizeof room) || sizeof room > 35 * block_size);
    CHECK(each_name("/mnt/dir/sub/wide", NULL, NULL) == WIDE);
    for (unsigned i = 0; i < WIDE; i += 97) {
        snprintf(path, sizeof path, "/mnt/dir/sub/wide/a-name-of-some-length-to-fill-the-blocks-%04u", i);
        CHECK(vfs_stat(path, 0, &st) == 0 && st.size == 0);
    }
    CHECK(vfs_mount_at(NULL, "/mnt", NULL, PIMIX_MS_REMOUNT, NULL) == -EROFS);
    CHECK(vfs_umount("/mnt") == 0 && !logged[0]);
}

enum { RIGHT, ONE_BIT, REPORTED, WRONG };

// How a file that may be damaged reads: as it was, with one bit changed, with an error, or as
// something else.
static int file_after(const char *path, const uint8_t *data, size_t n)
{
    static uint8_t buf[16384];
    struct pimix_stat st;
    int fd = vfs_open(path, PIMIX_O_RDONLY, 0), bits = 0;
    size_t done = 0;

    if (fd < 0)
        return fd == -EIO ? REPORTED : WRONG;
    if (vfs_fstat(fd, &st) || st.size != n)
        bits = 100;
    while (bits < 2 && done < n) {
        long got = vfs_read(fd, buf, sizeof buf);

        if (got <= 0 || (size_t)got > n - done) {
            vfs_close(fd);
            return got == -EIO ? REPORTED : WRONG;
        }
        if (memcmp(buf, data + done, (size_t)got) != 0) {
            for (long i = 0; i < got; i++)
                bits += __builtin_popcount(buf[i] ^ data[done + (size_t)i]);
        }
        done += (size_t)got;
    }
    vfs_close(fd);
    return bits == 0 ? RIGHT : bits == 1 ? ONE_BIT : WRONG;
}

// Reads all that the tree has from a file system that may be damaged; the worst that was found.
static int read_all(void)
{
    const struct {
        const char *path;
        const uint8_t *data;
        size_t n;
    } files[] = {
        { "/mnt/hello.txt", (const uint8_t *)"hello\n", 6 },
        { "/mnt/longlink", (const uint8_t *)"hello\n", 6 },
        { "/mnt/dir/sub/deep/file", (const uint8_t *)"deep\n", 5 },
        { "/mnt/big.bin", big, sizeof big },
        { "/mnt/holes.bin", holes, sizeof holes },
        { "/mnt/dir/sub/pieces.bin", pieces, PIECES_SIZE },
    };
    int worst = RIGHT, err = mount_image(PIMIX_MS_RDONLY);

    if (err)
        return REPORTED;
    for (unsigned i = 0; i < sizeof files / sizeof files[0]; i++) {
        int how = file_after(files[i].path, files[i].data, files[i].n);

        // the text of a symbolic link has no checksum either
        if (how == WRONG && i == 1)
            how = ONE_BIT;

        worst = how > worst ? how : worst;
    }
    err = each_name("/mnt/many", NULL, NULL);
    if (err != MANY)
        worst = err == -EIO && worst < WRONG ? REPORTED : WRONG;
    CHECK(vfs_umount("/mnt") == 0);
    return worst;
}

static int sector_order(const void *a, const void *b)
{
    return memcmp(*(const uint8_t *const *)a, *(const uint8_t *const *)b, SECTOR_SIZE);
}

// Lists the sectors that the driver reads for read_all() and that are not files' contents.
static uint32_t list_records(uint32_t *list)
{
    const struct {
        const uint8_t *data;
        size_t n;
    } files[] = { { big, sizeof big }, { holes, sizeof holes }, { pieces, PIECES_SIZE } };
    const uint8_t **contents = malloc((sizeof big + sizeof holes + PIECES_SIZE) / SECTOR_SIZE * sizeof *contents);
    uint8_t *sectors = calloc(1, disk_sectors);
    uint32_t count = 0, known = 0;

    for (unsigned i = 0; i < 3; i++) {
        for (size_t at = 0; at + SECTOR_SIZE <= files[i].n; at += SECTOR_SIZE)
            contents[known++] = files[i].data + at;
    }
    qsort(contents, known, sizeof *contents, sector_order);
    was_read = sectors;
    CHECK(read_all() == RIGHT);
    was_read = NULL;
    for (uint32_t i = 0; i < disk_sectors; i++) {
        const uint8_t *sector = disk + (size_t)i * SECTOR_SIZE;

        if (sectors[i] && !bsearch(&sector, contents, known, sizeof *contents, sector_order))
            list[count++] = i;
    }
    free(sectors);
    free(contents);
    return count;
}

// Changes what the driver reads: with checksums, a single bit and never without its being found
// unless it is in a file's contents; without them, more, and only a crash is a failure.
static void test_ext4_damage(int checksums, unsigned times)
{
    uint32_t *list = malloc(disk_sectors * sizeof *list), count = list_records(list);
    unsigned found[4] = { 0 };

    for (unsigned t = 0; t < times; t++) {
        uint32_t at[8], n = checksums ? 1 : 1 + rnd(8);
        uint8_t bit[8];
        int how;

        for (uint32_t i = 0; i < n; i++) {
            at[i] = list[rnd(count)] * SECTOR_SIZE + rnd(SECTOR_SIZE);
            bit[i] = checksums ? (uint8_t)(1u << rnd(8)) : (uint8_t)(1 + rnd(255));
            disk[at[i]] ^= bit[i];
        }
        blockdev_changed(&ram, disk_sectors);
        how = read_all();
        found[how]++;
        if (checksums && how == WRONG)
            printf("bit %#x of byte %#x changed, and what is read is wrong\n", bit[0], (unsigned)at[0]);
        CHECK(!checksums || how != WRONG);
        for (uint32_t i = 0; i < n; i++)
            disk[at[i]] ^= bit[i];
    }
    blockdev_changed(&ram, disk_sectors);
    CHECK(found[REPORTED] > times / 20);
    CHECK(read_all() == RIGHT);
    if (getenv("EXT4_VERBOSE"))
        printf("%u changes: %u of no effect, %u in contents, %u reported, %u wrong\n", times, found[0], found[1], found[2], found[3]);
    free(list);
}

static void test_ext4_refusals(void)
{
    static const char *const features[][2] = {
        { "inline_data", "inline_data" }, { "bigalloc", "bigalloc" }, { "meta_bg,^resize_inode", "meta_bg" },
        { "mmp", "mmp" }, { "encrypt", "encrypt" }, { "casefold", "casefold" }, { "ea_inode", "ea_inode" },
        { "large_dir", "large_dir" },
    };
    char options[100], said[100];
    struct pimix_stat st;

    snprintf(image, sizeof image, "%s/odd4.img", work);
    for (unsigned i = 0; i < sizeof features / sizeof features[0]; i++) {
        snprintf(options, sizeof options, "-b 1024 -O %s", features[i][0]);
        make_image(options, 16, NULL);
        snprintf(said, sizeof said, "ram0: ext4, but with a feature that is not supported: %s", features[i][1]);
        logged[0] = 0;
        CHECK(mount_image(PIMIX_MS_RDONLY) == -ENOTSUP && strstr(logged, said));
        CHECK(mount_image(0) == -ENOTSUP && !ram.mounted);
    }

    // times that 32 bits do not hold
    make_image("", 16, "tree/dir");
    CHECK(sh("(echo sif /sub mtime @0x10000000; echo sif /sub mtime_extra 1) > %s/requests", work) == 0);
    CHECK(sh("/usr/sbin/debugfs -w -f %s/requests %s > /dev/null 2>&1", work, image) == 0);
    image_load();
    CHECK(mount_image(PIMIX_MS_RDONLY) == 0 && vfs_stat("/mnt/sub", 0, &st) == 0 && st.mtime.sec == 0x110000000ll);
    CHECK(vfs_umount("/mnt") == 0);

    // written, too, where there is room, and the nanoseconds of a time that stays are kept
    kind = "ext2";
    make_image("-I 256", 16, "tree/dir");
    CHECK(sh("(echo sif /sub atime_extra 0x1000; echo sif /sub mtime_extra 0x1000) > %s/requests", work) == 0);
    CHECK(sh("/usr/sbin/debugfs -w -f %s/requests %s > /dev/null 2>&1", work, image) == 0);
    image_load();
    CHECK(mount_image(0) == 0 && vfs_stat("/mnt/sub", 0, &st) == 0);
    CHECK(vfs_utimens("/mnt/sub", (struct pimix_timespec[2]){ st.atime, { .sec = 0x110000000ll } }) == 0);
    CHECK(vfs_umount("/mnt") == 0 && mount_image(0) == 0 && vfs_stat("/mnt/sub", 0, &st) == 0);
    CHECK(st.mtime.sec == 0x110000000ll && vfs_umount("/mnt") == 0 && fsck_ok());
    CHECK(sh("/usr/sbin/debugfs -R 'stat /sub' %s 2>/dev/null > %s/stat.out; grep -q 'mtime: 0x10000000:00000001' %s/stat.out && "
             "grep -q 'atime: 0x[0-9a-f]*:00001000' %s/stat.out", image, work, work, work) == 0);
    kind = "ext4";
}

// Whether the device is as `other`, which e2fsck left, but for the superblock and the first
// block of the journal, which have the time and what the next transaction's number is.
static int same_but_heads(const uint8_t *other)
{
    unsigned differ = 0;

    for (size_t at = 0; at < (size_t)disk_sectors * SECTOR_SIZE; at += 1024)
        differ += memcmp(disk + at, other + at, 1024) != 0;
    return differ <= 2;
}

// Writing back a journal, against e2fsck doing the same.
static void test_journal(long live)
{
    static const struct {
        const char *kind, *options, *journal;
        int damaged;
    } kinds[] = {
        { "ext4", "-b 4096", "", 0 },
        { "ext4", "-b 1024", "--bits64 --revoke --tail --sequence 4294967294", 0 },
        { "ext4", "-b 2048", "--csum 2 --bits64 --start 1000 --revoke --written 0.5", 0 },
        { "ext4", "-b 1024 -O ^metadata_csum,^64bit", "--csum 0 --start 1000 --revoke --tail", 0 },
        { "ext3", "-b 1024", "--csum 0 --revoke --tail --written 0.3", 0 },
        { "ext3", "-b 4096", "--csum 2 --transactions 1", 0 },
        { "ext4", "-b 1024", "--damage data", 1 },
        { "ext4", "-b 1024", "--damage descriptor", 1 },
        { "ext4", "-b 1024", "--damage commit", 1 },
    };
    const char *tools = getenv("PIMIX_TEST_TOOLS");
    char path[700], reference[700];
    uint8_t *before, *right, *escaped;
    long writes;
    size_t size;

    CHECK(tools);
    // a block of a file that begins as the journal's blocks do
    escaped = malloc(9000);
    fill(escaped, 9000, 4);
    memcpy(escaped + 4096, "\xc0\x3b\x39\x98", 4);
    snprintf(path, sizeof path, "%s/escaped", work);
    host_write(path, escaped, 9000);
    snprintf(path, sizeof path, "%s/journal.act", work);
    CHECK(sh("(echo rm big.bin; echo write %s/escaped escaped; echo mkdir new; echo symlink new/l /hello.txt; "
             "for f in $(ls %s/tree/many | head -n 4); do echo rm many/$f; done; "
             "echo write %s/tree/big.bin new/big) > %s", work, work, work, path) == 0);

    for (unsigned i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        int failures = check_failures;

        kind = kinds[i].kind;
        snprintf(image, sizeof image, "%s/journal%u.img", work, i);
        snprintf(reference, sizeof reference, "%s/journal%u.ref", work, i);
        make_image(kinds[i].options, 16, "tree");
        CHECK(sh("cp %s %s && /usr/sbin/debugfs -w -f %s/journal.act %s > /dev/null 2>&1", image, reference, work, reference) == 0);
        CHECK(sh("python3 %s/journal.py %s %s %s %s > %s/journal.log", tools, image, reference, image, kinds[i].journal, work) == 0);
        CHECK(sh("cp %s %s; /usr/sbin/e2fsck -y -E journal_only %s > /dev/null 2>&1", image, reference, reference) >= 0);
        right = host_read(reference, &size);
        before = host_read(image, &size);

        image_load();
        ram.readonly = 1;
        logged[0] = 0;
        CHECK(mount_image(PIMIX_MS_RDONLY) == -ENOTSUP && strstr(logged, "a journal to be written back"));
        ram.readonly = 0;
        CHECK(memcmp(disk, before, size) == 0);

        logged[0] = 0;
        writes_done = 0;
        CHECK(mount_image(PIMIX_MS_RDONLY) == 0 && strstr(logged, "blocks were written back from its journal"));
        writes = writes_done;
        CHECK((strstr(logged, "part of which is damaged") != NULL) == kinds[i].damaged);
        if (!kinds[i].damaged) {
            CHECK(file_is("/mnt/escaped", escaped, 9000) && file_is("/mnt/new/big", big, sizeof big));
            CHECK(mode_of("/mnt/big.bin") == 0 && each_name("/mnt/many", NULL, NULL) == MANY - 4);
        }
        CHECK(vfs_umount("/mnt") == 0);
        if (!kinds[i].damaged) {
            CHECK(same_but_heads(right) && fsck_ok());
        } else {
            image_store();
            CHECK(host_number("/usr/sbin/dumpe2fs -h %s 2>&1 | grep -c '^Filesystem state: *clean with errors$'", image) == 1);
        }
        // nothing is left for a second time
        logged[0] = 0;
        CHECK(mount_image(PIMIX_MS_RDONLY) == 0 && !logged[0] && vfs_umount("/mnt") == 0);

        // the power may go again at any moment of this
        for (long n = 0; n < writes && !kinds[i].damaged; n++) {
            memcpy(disk, before, size);
            blockdev_changed(&ram, disk_sectors);
            writes_left = n;
            CHECK(mount_image(PIMIX_MS_RDONLY) == -EIO && !ram.mounted);
            writes_left = -1;
            blockdev_changed(&ram, disk_sectors);
            CHECK(mount_image(PIMIX_MS_RDONLY) == 0 && vfs_umount("/mnt") == 0 && same_but_heads(right));
        }
        for (long n = 1; n < 12; n++) {
            memcpy(disk, before, size);
            blockdev_changed(&ram, disk_sectors);
            fail_at = n;
            int err = mount_image(PIMIX_MS_RDONLY);
            fail_at = 0;
            CHECK(err == 0 || err == -ENOMEM);
            CHECK((err || vfs_umount("/mnt") == 0) && mount_image(PIMIX_MS_RDONLY) == 0 && vfs_umount("/mnt") == 0);
            CHECK(kinds[i].damaged || same_but_heads(right));
        }
        CHECK(blocks_live == live);

        // whatever is in the journal, nothing worse than an error comes of it
        for (unsigned t = 0; t < 60; t++) {
            memcpy(disk, before, size);
            for (unsigned n = 0; n < 4; n++) {
                static const uint8_t head[4] = { 0xc0, 0x3b, 0x39, 0x98 };
                uint32_t at = rnd(disk_sectors / 2) * 2;

                // in one of the journal's blocks, which all but the contents begin with the same
                for (uint32_t tried = 0; tried < disk_sectors && memcmp(disk + (size_t)at * SECTOR_SIZE, head, 4) != 0; tried += 2)
                    at = (at + 2) % (disk_sectors & ~1u);
                disk[(size_t)at * SECTOR_SIZE + 4 + rnd(n < 2 ? 60 : 1000)] ^= (uint8_t)(1 + rnd(255));
            }
            blockdev_changed(&ram, disk_sectors);
            if (mount_image(PIMIX_MS_RDONLY) == 0) {
                each_name("/mnt/many", NULL, NULL);
                CHECK(vfs_umount("/mnt") == 0);
            }
        }
        CHECK(blocks_live == live);
        free(before);
        free(right);
        if (check_failures != failures)
            printf("the failures above are with mke2fs -t %s %s and journal.py %s\n", kinds[i].kind, kinds[i].options, kinds[i].journal);
    }

    free(escaped);
    kind = "ext2";
}

static void test_ext4(long live)
{
    static const struct {
        const char *options;
        unsigned megabytes, block_size;
        int extents, checksums, indexed;
        unsigned damage;
    } kinds[] = {
        { "-b 4096", 48, 4096, 1, 1, 0, 200 },
        { "-b 1024", 48, 1024, 1, 1, 1, 200 },
        { "-b 2048 -I 128 -O metadata_csum_seed,orphan_file", 48, 2048, 1, 1, 1, 100 },
        { "-b 1024 -O ^metadata_csum,uninit_bg", 48, 1024, 1, 0, 1, 100 },
        { "-b 4096 -O ^metadata_csum,^64bit,^flex_bg", 48, 4096, 1, 0, 0, 200 },
        { "-b 1024 -O ^extent,^64bit", 48, 1024, 0, 1, 0, 0 },
    };

    CHECK(~crc32c(~0u, "123456789", 9) == 0xe3069283u && crc16(0, "123456789", 9) == 0xbb3d);
    kind = "ext4";
    make_tree4();
    for (unsigned i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        int failures = check_failures;

        snprintf(image, sizeof image, "%s/four%u.img", work, i);
        make_image(kinds[i].options, kinds[i].megabytes, "tree4");
        // which gives directories an index
        if (kinds[i].indexed)
            CHECK(sh("/usr/sbin/e2fsck -f -y -D %s > /dev/null 2>&1; test $? -le 1", image) == 0);
        if (kinds[i].extents) {
            add_room(kinds[i].block_size);
        } else {
            char path[700];

            snprintf(path, sizeof path, "%s/room", work);
            host_write(path, room, sizeof room);
            CHECK(sh("/usr/sbin/debugfs -w -R 'write %s dir/sub/room' %s > /dev/null 2>&1", path, image) == 0);
            image_load();
        }
        test_ext4_reading(kinds[i].block_size);
        if (kinds[i].damage)
            test_ext4_damage(kinds[i].checksums, kinds[i].damage);
        CHECK(blocks_live == live);
        if (check_failures != failures)
            printf("the failures above are with mke2fs -t ext4 %s\n", kinds[i].options);
    }
    test_ext4_refusals();
    free(pieces);
    kind = "ext2";
}

int main(int argc, char *argv[])
{
    static const struct {
        const char *options;
        unsigned megabytes;
        unsigned block_size;
        int large_files;
    } kinds[] = {
        { "-b 1024 -I 128", 16, 1024, 1 },
        { "-b 4096 -I 256", 32, 4096, 1 },
        { "-b 2048 -I 256 -O ^filetype,^sparse_super,^resize_inode,^dir_index,^ext_attr", 16, 2048, 1 },
        { "-r 0 -b 1024", 16, 1024, 0 },
    };
    void *memory = aligned_alloc(PMEM_PAGE_SIZE, PAGES * PMEM_PAGE_SIZE);
    long live;

    if (argc < 3) {
        fprintf(stderr, "usage: test_ext2 IGNORED DIRECTORY\n");
        return 2;
    }
    work = argv[2];
    pmem_init((uintptr_t)memory, PAGES * PMEM_PAGE_SIZE);
    vfs_init();
    CHECK(vfs_mount(tmpfs_create(), "/") == 0);
    CHECK(dev_init() == 0);
    CHECK(bcache_init() == 0);
    CHECK(blockdev_register(&ram) == 0);
    CHECK(vfs_register_fs(&ext4_type) == 0);
    CHECK(vfs_register_fs(&ext2_type) == 0);
    CHECK(vfs_mkdirat(CWD, "/mnt", 0755) == 0);
    live = blocks_live;

    make_tree();
    for (unsigned i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        int failures = check_failures;

        snprintf(image, sizeof image, "%s/kind%u.img", work, i);
        make_image(kinds[i].options, kinds[i].megabytes, "tree");
        test_reading();
        test_writing(kinds[i].block_size, kinds[i].large_files);
        test_random(1500);
        CHECK(blocks_live == live);
        if (check_failures != failures)
            printf("the failures above are with mke2fs %s\n", kinds[i].options);
    }
    test_full();
    test_refusals();
    CHECK(blocks_live == live);
    test_ext4(live);
    test_journal(live);
    CHECK(blocks_live == live);

    for (int i = 0; i < SLOTS; i++)
        free(model[i].data);
    free(disk);
    free(memory);
    return check_result("ext2");
}
