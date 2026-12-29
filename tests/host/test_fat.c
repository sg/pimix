// The FAT file system, run through the file layer's own calls on a device in this machine's
// memory, on volumes from mkfs.fat and the simulator's card tool in the directory argv[2] gives,
// with fsck.fat as the judge of what is left on them.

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
#include "fs/fat.h"
#include "fs/tmpfs.h"
#include "fs/vfs.h"
#include "fs_stubs.h"

#define PAGES    512u
#define DISK_MAX (80u << 20)

static uint8_t *disk, *snapshot;
static uint32_t disk_sectors;
static unsigned device_writes, sectors_read;
static int fail_reads;
static const char *work;
// the device the volume under test is on, and where on the whole device it begins
static const char *device = "/dev/ram0";
static uint32_t volume_start;

// the writes to the device in their order, while they are kept
struct kept_write {
    uint32_t sector;
    uint32_t count;
    uint8_t *data;
};
static struct kept_write *kept;
static size_t kept_count, kept_room;
static int keeping;

static int ram_read(struct blockdev *dev, uint32_t sector, uint32_t count, void *buf)
{
    (void)dev;
    CHECK(sector + count <= disk_sectors);
    if (fail_reads)
        return -EIO;
    sectors_read += count;
    memcpy(buf, disk + (size_t)sector * SECTOR_SIZE, (size_t)count * SECTOR_SIZE);
    return 0;
}

static int ram_write(struct blockdev *dev, uint32_t sector, uint32_t count, const void *buf)
{
    (void)dev;
    CHECK(sector + count <= disk_sectors);
    device_writes++;
    if (keeping) {
        if (kept_count == kept_room) {
            kept_room = kept_room * 2 + 256;
            kept = realloc(kept, kept_room * sizeof *kept);
        }
        kept[kept_count] = (struct kept_write){ sector, count, malloc((size_t)count * SECTOR_SIZE) };
        memcpy(kept[kept_count++].data, buf, (size_t)count * SECTOR_SIZE);
    }
    memcpy(disk + (size_t)sector * SECTOR_SIZE, buf, (size_t)count * SECTOR_SIZE);
    return 0;
}

static const struct blockdev_ops ram_ops = { .read = ram_read, .write = ram_write };
static struct blockdev parts[BLOCK_PARTS_MAX] = {
    { .name = "ram0p1" }, { .name = "ram0p2" }, { .name = "ram0p3" }, { .name = "ram0p4" },
};
static struct blockdev ram = { .name = "ram0", .ops = &ram_ops, .parts = parts };

// Helpers.

// Puts an image file on the device, as a card put in the slot.
static int load(const char *name)
{
    char path[600];
    FILE *f;
    size_t size;

    snprintf(path, sizeof path, "%s/%s", work, name);
    f = fopen(path, "rb");
    if (!f)
        return 0;
    size = fread(disk, 1, DISK_MAX, f);
    fclose(f);
    disk_sectors = (uint32_t)(size / SECTOR_SIZE);
    blockdev_changed(&ram, disk_sectors);
    logged[0] = 0;
    return size > 0;
}

// Has fsck.fat read the volume as the device now has it; 1 if it finds nothing wrong, and if
// not its report is shown, unless that is what was expected.
static int fsck_finds(int expected)
{
    char path[600], command[1400];
    FILE *f;
    int ok;

    snprintf(path, sizeof path, "%s/check.img", work);
    f = fopen(path, "wb");
    if (!f)
        return 0;
    fwrite(disk + (size_t)volume_start * SECTOR_SIZE, SECTOR_SIZE, disk_sectors - volume_start, f);
    fclose(f);
    snprintf(command, sizeof command, "fsck.fat -n '%s' > '%s/fsck.log' 2>&1", path, work);
    ok = system(command) == 0;
    if (ok == expected) {
        snprintf(command, sizeof command, "cat '%s/fsck.log'", work);
        if (system(command) != 0)
            printf("     and fsck.fat's report could not be shown\n");
    }
    return !ok;
}

static int fsck_ok(void)
{
    return !fsck_finds(0);
}

// Has fsck.fat put right what it finds, as a PC would be asked to for a card that was pulled
// out while in use, and puts the result back on the device.
static int repaired(void)
{
    char path[600], command[1400];
    FILE *f;
    int status;

    snprintf(path, sizeof path, "%s/check.img", work);
    f = fopen(path, "wb");
    if (!f)
        return 0;
    fwrite(disk + (size_t)volume_start * SECTOR_SIZE, SECTOR_SIZE, disk_sectors - volume_start, f);
    fclose(f);
    snprintf(command, sizeof command, "fsck.fat -a '%s' > '%s/fsck.log' 2>&1", path, work);
    // fsck.fat's status is 1 when it found something and put it right
    status = system(command);
    f = fopen(path, "rb");
    if (!f)
        return 0;
    if (fread(disk + (size_t)volume_start * SECTOR_SIZE, SECTOR_SIZE, disk_sectors - volume_start, f) !=
        disk_sectors - volume_start)
        status = -1;
    fclose(f);
    blockdev_changed(&ram, disk_sectors);
    return status == 256;
}

static int mount_it(uint32_t flags)
{
    return vfs_mount_at(device, "/mnt", NULL, flags, NULL);
}

// Unmounts the volume, has it checked, and mounts it again.
static int checked(void)
{
    int ok = vfs_umount("/mnt") == 0 && fsck_ok();

    return mount_it(0) == 0 && ok;
}

static int put(const char *path, const char *text)
{
    int fd = vfs_open(path, PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_TRUNC, 0644);

    if (fd < 0)
        return fd;
    long n = vfs_write(fd, text, strlen(text));
    vfs_close(fd);
    return n == (long)strlen(text) ? 0 : n < 0 ? (int)n : -1;
}

static const char *get(const char *path)
{
    static char buf[512];
    int fd = vfs_open(path, PIMIX_O_RDONLY, 0);

    if (fd < 0) {
        snprintf(buf, sizeof buf, "<error %d>", fd);
        return buf;
    }
    long n = vfs_read(fd, buf, sizeof buf - 1);
    buf[n < 0 ? 0 : n] = 0;
    vfs_close(fd);
    return buf;
}

static int same(const char *a, const char *b)
{
    if (strcmp(a, b) != 0)
        printf("     got \"%s\", expected \"%s\"\n", a, b);
    return strcmp(a, b) == 0;
}

// Counts the entries of a directory other than "." and "..", and says in *found whether one
// is spelled exactly as name.
static int entries(const char *path, const char *name, int *found)
{
    char buf[700];
    int count = 0, dots = 0;
    int fd = vfs_open(path, PIMIX_O_RDONLY | PIMIX_O_DIRECTORY, 0);

    if (found)
        *found = 0;
    if (fd < 0)
        return fd;
    for (;;) {
        long got = vfs_getdents(fd, buf, sizeof buf);

        if (got <= 0) {
            CHECK(got == 0);
            break;
        }
        for (long at = 0; at < got;) {
            struct pimix_dirent *d = (struct pimix_dirent *)(buf + at);

            if (strcmp(d->name, ".") == 0 || strcmp(d->name, "..") == 0)
                dots++;
            else
                count++;
            if (found && name && strcmp(d->name, name) == 0)
                *found = 1;
            at += d->reclen;
        }
    }
    vfs_close(fd);
    CHECK(dots == 2);
    return count;
}

static int listed(const char *dir, const char *name)
{
    int found;

    entries(dir, name, &found);
    return found;
}

static const char *cwd(void)
{
    static char buf[PIMIX_PATH_MAX];

    return vfs_getcwd(buf, sizeof buf) > 0 ? buf : "<error>";
}

static uint64_t free_clusters(void)
{
    struct pimix_statfs st;

    return vfs_statfs("/mnt", &st) == 0 ? st.bfree : (uint64_t)-1;
}

static uint8_t pattern(uint64_t i, unsigned seed)
{
    return (uint8_t)(i * 131 + (i >> 8) * 7 + seed);
}

// Writes size bytes of a pattern to a file, chunk bytes at a time; returns what was written.
static long long write_pattern(const char *path, uint64_t size, unsigned seed, size_t chunk)
{
    uint8_t *buf = malloc(chunk);
    long long done = 0;
    int fd = vfs_open(path, PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_TRUNC, 0644);

    if (fd < 0) {
        free(buf);
        return fd;
    }
    while ((uint64_t)done < size) {
        size_t n = size - (uint64_t)done < chunk ? (size_t)(size - (uint64_t)done) : chunk;

        for (size_t i = 0; i < n; i++)
            buf[i] = pattern((uint64_t)done + i, seed);
        long put = vfs_write(fd, buf, n);
        if (put <= 0)
            break;
        done += put;
        if ((size_t)put < n)
            break;
    }
    vfs_close(fd);
    free(buf);
    return done;
}

// 1 if a file is size bytes of the pattern.
static int is_pattern(const char *path, uint64_t size, unsigned seed, size_t chunk)
{
    uint8_t *buf = malloc(chunk);
    struct pimix_stat st;
    uint64_t done = 0;
    int ok = 1, fd = vfs_open(path, PIMIX_O_RDONLY, 0);

    if (fd < 0 || vfs_fstat(fd, &st) != 0 || st.size != size)
        ok = 0;
    while (ok && done < size) {
        long got = vfs_read(fd, buf, chunk);

        if (got <= 0) {
            ok = 0;
            break;
        }
        for (long i = 0; i < got && ok; i++)
            ok = buf[i] == pattern(done + (uint64_t)i, seed);
        done += (uint64_t)got;
    }
    if (ok && vfs_read(fd, buf, chunk) != 0)
        ok = 0;
    if (fd >= 0)
        vfs_close(fd);
    free(buf);
    return ok;
}

// The tests.

static void test_names(void)
{
    char longest[300];
    int fd;

    CHECK(vfs_mkdir("/mnt/n", 0755) == 0);
    CHECK(put("/mnt/n/README.TXT", "upper") == 0);
    CHECK(put("/mnt/n/notes.txt", "lower") == 0);
    CHECK(put("/mnt/n/Makefile", "mixed short") == 0);
    CHECK(put("/mnt/n/Mixed Case Name.Text", "mixed") == 0);
    CHECK(put("/mnt/n/.profile", "dot") == 0);
    CHECK(put("/mnt/n/a.b.c.d", "dots") == 0);
    CHECK(put("/mnt/n/x+y=z;[1],2", "signs") == 0);
    CHECK(put("/mnt/n/caf\xc3\xa9.txt", "accent") == 0);
    CHECK(put("/mnt/n/\xe4\xb8\xad\xe6\x96\x87.txt", "han") == 0);
    CHECK(put("/mnt/n/\xf0\x9f\x98\x80 smile", "beyond the first plane") == 0);
    memset(longest, 'n', 7 + 251);
    memcpy(longest, "/mnt/n/", 7);
    memcpy(longest + 7 + 251, ".txt", 5);
    CHECK(strlen(longest + 7) == 255 && put(longest, "longest") == 0);

    // every name is listed as it was given
    CHECK(entries("/mnt/n", NULL, NULL) == 11);
    CHECK(listed("/mnt/n", "README.TXT") && listed("/mnt/n", "notes.txt") && listed("/mnt/n", "Makefile"));
    CHECK(listed("/mnt/n", "Mixed Case Name.Text") && listed("/mnt/n", ".profile") && listed("/mnt/n", "a.b.c.d"));
    CHECK(listed("/mnt/n", "x+y=z;[1],2") && listed("/mnt/n", "caf\xc3\xa9.txt"));
    CHECK(listed("/mnt/n", "\xe4\xb8\xad\xe6\x96\x87.txt") && listed("/mnt/n", "\xf0\x9f\x98\x80 smile"));
    CHECK(listed("/mnt/n", longest + 7));

    // and found whatever capitals it is asked for with
    CHECK(same(get("/mnt/n/readme.txt"), "upper") && same(get("/mnt/n/NOTES.TXT"), "lower"));
    CHECK(same(get("/mnt/n/MAKEFILE"), "mixed short") && same(get("/mnt/n/mixed case NAME.text"), "mixed"));
    CHECK(same(get("/mnt/n/.PROFILE"), "dot") && same(get("/mnt/n/CAF\xc3\x89.TXT"), "accent"));
    CHECK(same(get("/mnt/n/\xe4\xb8\xad\xe6\x96\x87.TXT"), "han") && same(get(longest), "longest"));
    CHECK(same(get("/mnt/n/\xf0\x9f\x98\x80 SMILE"), "beyond the first plane"));
    CHECK(vfs_open("/mnt/n/Readme.Txt", PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_EXCL, 0644) == -EEXIST);
    CHECK(put("/mnt/n/Readme.Txt", "again") == 0 && same(get("/mnt/n/README.TXT"), "again"));
    CHECK(listed("/mnt/n", "README.TXT") && !listed("/mnt/n", "Readme.Txt") && entries("/mnt/n", NULL, NULL) == 11);

    // a file is found by the short name it was given beside its long one, which no other
    // file can then have
    CHECK(same(get("/mnt/n/MIXEDC~1.TEX"), "mixed") && same(get("/mnt/n/profil~1"), "dot"));
    CHECK(vfs_open("/mnt/n/mixedc~1.tex", PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_EXCL, 0644) == -EEXIST);

    // names that Windows would not take, and names that are not text
    CHECK(put("/mnt/n/a?b", "x") == -EINVAL && put("/mnt/n/a:b", "x") == -EINVAL && put("/mnt/n/a\"b", "x") == -EINVAL);
    CHECK(put("/mnt/n/a*b", "x") == -EINVAL && put("/mnt/n/a<b", "x") == -EINVAL && put("/mnt/n/a|b", "x") == -EINVAL);
    CHECK(put("/mnt/n/a\\b", "x") == -EINVAL && put("/mnt/n/a\x01", "x") == -EINVAL);
    CHECK(put("/mnt/n/ends with a dot.", "x") == -EINVAL && put("/mnt/n/ends with a space ", "x") == -EINVAL);
    CHECK(put("/mnt/n/\xff\xfe", "x") == -EINVAL && put("/mnt/n/\xc3", "x") == -EINVAL);
    CHECK(vfs_mkdir("/mnt/n/a?b", 0755) == -EINVAL && vfs_rename("/mnt/n/notes.txt", "/mnt/n/a>b") == -EINVAL);
    CHECK(vfs_open("/mnt/n/a?b", PIMIX_O_RDONLY, 0) == -ENOENT && vfs_open("/mnt/n/\xff", PIMIX_O_RDONLY, 0) == -ENOENT);
    CHECK(vfs_unlink("/mnt/n/a?b") == -ENOENT && vfs_rename("/mnt/n/a?b", "/mnt/n/c") == -ENOENT);
    longest[7 + 255] = 'x';
    longest[7 + 256] = 0;
    CHECK(put(longest, "x") == -ENAMETOOLONG);
    longest[7 + 255] = 0;
    CHECK(entries("/mnt/n", NULL, NULL) == 11);

    // what FAT has no way to store
    CHECK(vfs_mknod("/mnt/n/fifo", S_IFIFO | 0600, 0) == -EPERM && vfs_symlink("notes.txt", "/mnt/n/link") == -EPERM);
    CHECK(vfs_link("/mnt/n/notes.txt", "/mnt/n/second") == -EPERM);

    // Long names that begin alike get short names with numbers, which are counted up from
    // the lowest that is free.
    CHECK(vfs_mkdir("/mnt/n/alike", 0755) == 0);
    for (int i = 1; i <= 300; i++) {
        char path[64], text[16];

        snprintf(path, sizeof path, "/mnt/n/alike/same stem file %03d.data", i);
        snprintf(text, sizeof text, "%d", i);
        CHECK(put(path, text) == 0);
    }
    CHECK(entries("/mnt/n/alike", NULL, NULL) == 300);
    CHECK(same(get("/mnt/n/alike/SAMEST~1.DAT"), "1") && same(get("/mnt/n/alike/SAMEST~9.DAT"), "9"));
    CHECK(same(get("/mnt/n/alike/SAMES~10.DAT"), "10") && same(get("/mnt/n/alike/SAME~300.DAT"), "300"));
    CHECK(same(get("/mnt/n/alike/same stem file 257.data"), "257"));
    CHECK(vfs_unlink("/mnt/n/alike/same stem file 005.data") == 0 && put("/mnt/n/alike/Same Stem File 5.data", "new 5") == 0);
    CHECK(same(get("/mnt/n/alike/SAMEST~5.DAT"), "new 5"));

    // a file opened by one name and by another is one file
    fd = vfs_open("/mnt/n/Mixed Case Name.Text", PIMIX_O_WRONLY | PIMIX_O_APPEND, 0);
    CHECK(fd >= 0 && vfs_write(fd, " twice", 6) == 6 && same(get("/mnt/n/MIXEDC~1.TEX"), "mixed twice"));
    CHECK(vfs_close(fd) == 0);
    CHECK(checked());
    CHECK(same(get("/mnt/n/alike/same stem file 300.data"), "300") && same(get("/mnt/n/readme.txt"), "again"));
    CHECK(listed("/mnt/n", "\xf0\x9f\x98\x80 smile") && listed("/mnt/n", longest + 7) && same(get(longest), "longest"));
}

static void test_directories(void)
{
    struct pimix_stat st, in_parent;
    int fd;

    CHECK(vfs_mkdir("/mnt/d", 0755) == 0 && vfs_mkdir("/mnt/d/e", 0700) == 0 && vfs_mkdir("/mnt/d/e/Deep Down", 0755) == 0);
    CHECK(put("/mnt/d/e/Deep Down/file", "at the bottom") == 0);
    CHECK(vfs_mkdir("/mnt/d", 0755) == -EEXIST && vfs_mkdir("/mnt/D", 0755) == -EEXIST && vfs_mkdir("/mnt/d/e/DEEPDO~1", 0755) == -EEXIST);
    CHECK(vfs_stat("/mnt/d/e", 1, &st) == 0 && st.mode == (S_IFDIR | 0755) && st.uid == 0);
    CHECK(vfs_stat("/mnt/d/e/Deep Down/file", 1, &st) == 0 && st.mode == (S_IFREG | 0644) && st.size == 13 && st.nlink == 1);
    CHECK(vfs_rmdir("/mnt/d") == -ENOTEMPTY && vfs_rmdir("/mnt/d/e/Deep Down/file") == -ENOTDIR);
    CHECK(vfs_unlink("/mnt/d/e") == -EISDIR && vfs_rmdir("/mnt/d/none") == -ENOENT);
    fd = vfs_open("/mnt/d/e", PIMIX_O_WRONLY, 0);
    CHECK(fd == -EISDIR);

    // up and down, and across the place the volume is mounted
    CHECK(vfs_chdir("/mnt/d/e/deep down") == 0 && same(cwd(), "/mnt/d/e/Deep Down") && same(get("file"), "at the bottom"));
    CHECK(vfs_chdir("..") == 0 && same(cwd(), "/mnt/d/e") && same(get("../e/./Deep Down/file"), "at the bottom"));
    CHECK(vfs_chdir("../..") == 0 && same(cwd(), "/mnt") && vfs_chdir("..") == 0 && same(cwd(), "/"));
    CHECK(vfs_stat("/mnt/d/e/..", 1, &st) == 0 && vfs_stat("/mnt/d", 1, &in_parent) == 0 && st.ino == in_parent.ino);
    CHECK(vfs_stat("/mnt/d/..", 1, &st) == 0 && vfs_stat("/mnt", 1, &in_parent) == 0 && st.ino == in_parent.ino);
    CHECK(entries("/mnt/d", NULL, NULL) == 1 && entries("/mnt/d/e/Deep Down", NULL, NULL) == 1);

    // a directory that is removed while it is someone's current one
    CHECK(vfs_mkdir("/mnt/d/gone", 0755) == 0 && vfs_chdir("/mnt/d/gone") == 0 && vfs_rmdir("/mnt/d/gone") == 0);
    CHECK(put("new", "x") == -ENOENT && vfs_mkdir("sub", 0755) == -ENOENT && entries(".", NULL, NULL) == 0);
    CHECK(vfs_stat("/mnt/d/gone", 1, &st) == -ENOENT && vfs_chdir("/") == 0);

    CHECK(vfs_mkdir("/mnt/d/empty", 0755) == 0 && vfs_rmdir("/mnt/d/EMPTY") == 0 && !listed("/mnt/d", "empty"));
    CHECK(checked());
    CHECK(vfs_chdir("/mnt/d/e/Deep Down") == 0 && vfs_chdir("..") == 0 && same(cwd(), "/mnt/d/e") && vfs_chdir("/") == 0);
}

static void test_rename(void)
{
    struct pimix_stat st;
    int fd;

    CHECK(vfs_mkdir("/mnt/r", 0755) == 0 && vfs_mkdir("/mnt/r/to", 0755) == 0);
    CHECK(put("/mnt/r/one", "one") == 0 && vfs_rename("/mnt/r/one", "/mnt/r/two") == 0);
    CHECK(same(get("/mnt/r/two"), "one") && vfs_stat("/mnt/r/one", 1, &st) == -ENOENT);
    CHECK(vfs_rename("/mnt/r/one", "/mnt/r/three") == -ENOENT);
    // onto a file that is there, which goes
    CHECK(put("/mnt/r/three", "three") == 0 && vfs_rename("/mnt/r/two", "/mnt/r/three") == 0);
    CHECK(same(get("/mnt/r/three"), "one") && entries("/mnt/r", NULL, NULL) == 2);
    // to itself, and to itself with other capitals
    CHECK(vfs_rename("/mnt/r/three", "/mnt/r/three") == 0 && listed("/mnt/r", "three"));
    CHECK(vfs_rename("/mnt/r/three", "/mnt/r/Three") == 0 && listed("/mnt/r", "Three") && !listed("/mnt/r", "three"));
    CHECK(vfs_rename("/mnt/r/THREE", "/mnt/r/Three Of Them.Text") == 0 && same(get("/mnt/r/three of them.text"), "one"));
    CHECK(vfs_rename("/mnt/r/three of them.text", "/mnt/r/Three of them.text") == 0);
    CHECK(listed("/mnt/r", "Three of them.text") && entries("/mnt/r", NULL, NULL) == 2);
    // to another directory
    CHECK(vfs_rename("/mnt/r/Three of them.text", "/mnt/r/to/3") == 0 && same(get("/mnt/r/to/3"), "one"));
    CHECK(entries("/mnt/r", NULL, NULL) == 1);

    // a file that is open stays the same file under its new name
    fd = vfs_open("/mnt/r/to/3", PIMIX_O_RDWR | PIMIX_O_APPEND, 0);
    CHECK(fd >= 0 && vfs_rename("/mnt/r/to/3", "/mnt/r/Moved While Open") == 0);
    CHECK(vfs_write(fd, " more", 5) == 5 && vfs_fstat(fd, &st) == 0 && st.size == 8 && vfs_close(fd) == 0);
    CHECK(same(get("/mnt/r/moved while open"), "one more") && entries("/mnt/r/to", NULL, NULL) == 0);
    CHECK(put("/mnt/r/to/3", "another") == 0 && same(get("/mnt/r/Moved While Open"), "one more"));

    // directories
    CHECK(vfs_mkdir("/mnt/r/dir", 0755) == 0 && vfs_mkdir("/mnt/r/dir/sub", 0755) == 0 && put("/mnt/r/dir/sub/f", "f") == 0);
    CHECK(vfs_rename("/mnt/r/dir", "/mnt/r/dir/sub/inside") == -EINVAL && vfs_rename("/mnt/r/dir", "/mnt/r/dir/inside") == -EINVAL);
    CHECK(vfs_rename("/mnt/r/dir", "/mnt/r/Moved While Open") == -ENOTDIR);
    CHECK(vfs_rename("/mnt/r/Moved While Open", "/mnt/r/dir") == -EISDIR);
    CHECK(vfs_rename("/mnt/r/to", "/mnt/r/dir") == -ENOTEMPTY && vfs_unlink("/mnt/r/to/3") == 0);
    CHECK(vfs_rename("/mnt/r/dir/sub", "/mnt/r/to") == 0 && same(get("/mnt/r/to/f"), "f"));
    CHECK(entries("/mnt/r/dir", NULL, NULL) == 0 && entries("/mnt/r", NULL, NULL) == 3);
    // the way up from a directory that was moved is to where it now is
    CHECK(vfs_rename("/mnt/r/to", "/mnt/r/dir/A Longer Name") == 0 && vfs_chdir("/mnt/r/dir/a longer name") == 0);
    CHECK(same(cwd(), "/mnt/r/dir/A Longer Name") && vfs_chdir("..") == 0 && same(cwd(), "/mnt/r/dir"));
    // and one that is moved while it is the current directory
    CHECK(vfs_chdir("/mnt/r/dir/A Longer Name") == 0 && vfs_rename("/mnt/r/dir/A Longer Name", "/mnt/back") == 0);
    CHECK(same(cwd(), "/mnt/back") && same(get("f"), "f") && same(get("../back/f"), "f") && vfs_chdir("/") == 0);
    CHECK(vfs_rename("/mnt/back", "/mnt/r/dir") == 0 && same(get("/mnt/r/dir/f"), "f"));
    CHECK(checked());
    CHECK(vfs_chdir("/mnt/r/dir") == 0 && vfs_chdir("..") == 0 && same(cwd(), "/mnt/r") && vfs_chdir("/") == 0);
    CHECK(same(get("/mnt/r/Moved While Open"), "one more") && same(get("/mnt/r/dir/f"), "f"));
}

static void test_contents(uint32_t cluster)
{
    static uint8_t buf[70000];
    struct pimix_stat st;
    uint64_t before;
    int64_t at;
    int fd, ok = 1;

    CHECK(vfs_mkdir("/mnt/c", 0755) == 0);
    before = free_clusters();

    // a file read and written in pieces of every kind
    CHECK(write_pattern("/mnt/c/odd", 300007, 1, 7777) == 300007 && is_pattern("/mnt/c/odd", 300007, 1, 5000));
    CHECK(is_pattern("/mnt/c/odd", 300007, 1, 1) && is_pattern("/mnt/c/odd", 300007, 1, 65536));
    fd = vfs_open("/mnt/c/odd", PIMIX_O_RDWR, 0);
    CHECK(fd >= 0);
    for (int i = 0; i < 200 && ok; i++) {
        uint64_t offset = (uint64_t)(i * 7919 % 300) * 1000 + (uint64_t)i;
        long got = vfs_pread(fd, buf, 1500, offset);

        ok = got == (offset + 1500 <= 300007 ? 1500 : (long)(300007 - offset));
        for (long j = 0; j < got && ok; j++)
            ok = buf[j] == pattern(offset + (uint64_t)j, 1);
    }
    CHECK(ok);
    CHECK(vfs_pread(fd, buf, 10, 300007) == 0 && vfs_pread(fd, buf, 10, 1u << 30) == 0);
    // overwritten in the middle, across sectors and clusters
    memset(buf, 'M', 5000);
    CHECK(vfs_pwrite(fd, buf, 5000, 1234) == 5000 && vfs_pread(fd, buf, 5002, 1233) == 5002);
    CHECK(buf[0] == pattern(1233, 1) && buf[1] == 'M' && buf[5000] == 'M' && buf[5001] == pattern(6234, 1));
    CHECK(vfs_fstat(fd, &st) == 0 && st.size == 300007);
    CHECK(free_clusters() == before - (300007 + cluster - 1) / cluster);

    // cut short, and made longer again with zeros
    CHECK(vfs_ftruncate(fd, 3001) == 0 && vfs_fstat(fd, &st) == 0 && st.size == 3001);
    CHECK(free_clusters() == before - (3001 + cluster - 1) / cluster);
    CHECK(vfs_ftruncate(fd, 70000) == 0 && vfs_pread(fd, buf, 70000, 0) == 70000);
    for (int i = 0; i < 70000 && ok; i++)
        ok = buf[i] == (i >= 3001 ? 0 : i >= 1234 ? 'M' : pattern((uint64_t)i, 1));
    CHECK(ok);
    CHECK(vfs_ftruncate(fd, 0) == 0 && free_clusters() == before && vfs_pread(fd, buf, 10, 0) == 0);
    // written far past its end: what lies between is zeros
    at = 50001;
    CHECK(vfs_lseek(fd, &at, 0) == 0 && vfs_write(fd, "tail", 4) == 4 && vfs_fstat(fd, &st) == 0 && st.size == 50005);
    CHECK(vfs_pread(fd, buf, 60000, 0) == 50005 && memcmp(buf + 50001, "tail", 4) == 0);
    for (int i = 0; i < 50001 && ok; i++)
        ok = buf[i] == 0;
    CHECK(ok);
    CHECK(vfs_close(fd) == 0 && vfs_truncate("/mnt/c/odd", 20) == 0 && vfs_truncate("/mnt/c/none", 0) == -ENOENT);
    CHECK(vfs_stat("/mnt/c/odd", 1, &st) == 0 && st.size == 20);

    // A file that is removed while it is open goes on as it was until it is closed, and the
    // place of its entry can be another file's meanwhile.
    CHECK(write_pattern("/mnt/c/open", 40000, 2, 4096) == 40000);
    fd = vfs_open("/mnt/c/open", PIMIX_O_RDWR, 0);
    CHECK(fd >= 0 && vfs_unlink("/mnt/c/open") == 0 && vfs_stat("/mnt/c/open", 1, &st) == -ENOENT);
    CHECK(put("/mnt/c/open", "the next one") == 0);
    CHECK(vfs_pread(fd, buf, 40000, 0) == 40000 && buf[39999] == pattern(39999, 2));
    CHECK(vfs_pwrite(fd, "still here", 10, 60000) == 10 && vfs_fstat(fd, &st) == 0 && st.size == 60010 && st.nlink == 0);
    CHECK(free_clusters() == before - 1 - 1 - (60010 + cluster - 1) / cluster);
    CHECK(vfs_close(fd) == 0 && free_clusters() == before - 2 && same(get("/mnt/c/open"), "the next one"));

    // an empty file has no cluster, and gets one when it is first written
    fd = vfs_open("/mnt/c/empty", PIMIX_O_RDWR | PIMIX_O_CREAT, 0644);
    CHECK(fd >= 0 && free_clusters() == before - 2 && vfs_read(fd, buf, 10) == 0);
    CHECK(vfs_write(fd, "x", 1) == 1 && free_clusters() == before - 3 && vfs_write(fd, buf, 0) == 0);
    CHECK(vfs_close(fd) == 0);
    CHECK(checked());
    CHECK(same(get("/mnt/c/empty"), "x") && same(get("/mnt/c/open"), "the next one") && free_clusters() == before - 3);
}

static void test_attributes(void)
{
    struct pimix_timespec times[2] = { { .sec = 1700000000 }, { .sec = 1600000000 } };
    struct pimix_timespec early[2] = { { .sec = 86400 }, { .sec = 86400 } };
    // 1980-01-01 00:00:00, 2000-02-29 23:59:58, 2024-03-01 00:00:00, 2100-02-28 23:59:58,
    // 2100-03-01 00:00:00 and 2107-12-31 23:59:58
    static const int64_t kept[] = { 315532800, 951868798, 1709251200, 4107542398, 4107542400, 4354819198 };
    struct pimix_stat st;
    char path[32];

    CHECK(put("/mnt/attr", "x") == 0 && vfs_stat("/mnt/attr", 1, &st) == 0);
    // the time is the stand-in clock's, kept to the two seconds FAT has room for
    CHECK(st.mtime.sec == 1767225600 && st.mode == (S_IFREG | 0644));
    CHECK(vfs_chmod("/mnt/attr", 0400) == 0 && vfs_stat("/mnt/attr", 1, &st) == 0 && st.mode == (S_IFREG | 0444));
    CHECK(vfs_utimens("/mnt/attr", times) == 0 && vfs_stat("/mnt/attr", 1, &st) == 0 && st.mtime.sec == 1600000000);
    CHECK(vfs_chown("/mnt/attr", 5, 6) == -EPERM && vfs_stat("/mnt/attr", 1, &st) == 0 && st.uid == 0 && st.gid == 0);
    CHECK(vfs_chown("/mnt/attr", 0, 0) == 0 && vfs_chmod("/mnt/d", 0700) == 0);
    CHECK(vfs_stat("/mnt/d", 1, &st) == 0 && st.mode == (S_IFDIR | 0755));
    // Times from the first second FAT can keep to the last, with the ends of months in years
    // that are and are not leap years; one before the first becomes the first, and an odd
    // second the even one before it.
    for (unsigned i = 0; i < sizeof kept / sizeof kept[0]; i++) {
        struct pimix_timespec set[2] = { { .nsec = PIMIX_UTIME_OMIT }, { .sec = kept[i] + (i == 2) } };

        snprintf(path, sizeof path, "/mnt/time%u", i);
        CHECK(put(path, "t") == 0 && vfs_utimens(path, set) == 0);
    }
    CHECK(put("/mnt/time-early", "t") == 0 && vfs_utimens("/mnt/time-early", early) == 0);
    CHECK(checked());
    for (unsigned i = 0; i < sizeof kept / sizeof kept[0]; i++) {
        snprintf(path, sizeof path, "/mnt/time%u", i);
        CHECK(vfs_stat(path, 1, &st) == 0 && st.mtime.sec == kept[i] && vfs_unlink(path) == 0);
    }
    CHECK(vfs_stat("/mnt/time-early", 1, &st) == 0 && st.mtime.sec == 315532800 && vfs_unlink("/mnt/time-early") == 0);
    CHECK(vfs_stat("/mnt/attr", 1, &st) == 0 && st.mode == (S_IFREG | 0444) && st.mtime.sec == 1600000000);
    // the day a file was last read is kept, and not the time of day
    CHECK(st.atime.sec == 1700000000 - 1700000000 % 86400);
    CHECK(vfs_chmod("/mnt/attr", 0666) == 0 && vfs_stat("/mnt/attr", 1, &st) == 0 && st.mode == (S_IFREG | 0644));
    CHECK(vfs_unlink("/mnt/attr") == 0);
}

// Many entries in one directory, which grows a cluster at a time and has its free places
// used again.
static void test_many(void)
{
    char path[80];
    uint64_t before = free_clusters();
    int ok = 1;

    CHECK(vfs_mkdir("/mnt/many", 0755) == 0);
    for (int i = 0; i < 600 && ok; i++) {
        snprintf(path, sizeof path, "/mnt/many/Entry number %04d of many.txt", i);
        ok = put(path, path + 10) == 0;
    }
    CHECK(ok && entries("/mnt/many", NULL, NULL) == 600);
    for (int i = 0; i < 600 && ok; i += 2) {
        snprintf(path, sizeof path, "/mnt/many/entry NUMBER %04d of many.txt", i);
        ok = vfs_unlink(path) == 0;
    }
    CHECK(ok && entries("/mnt/many", NULL, NULL) == 300);
    uint64_t grown = free_clusters();
    // names of other lengths go where those were, and the directory need not grow
    for (int i = 0; i < 300 && ok; i++) {
        snprintf(path, sizeof path, i % 3 ? "/mnt/many/n%d" : "/mnt/many/A rather longer name than before %d.txt", i);
        ok = vfs_mkdir(path, 0755) == 0;
    }
    CHECK(ok && entries("/mnt/many", NULL, NULL) == 600);
    for (int i = 1; i < 600 && ok; i += 2) {
        snprintf(path, sizeof path, "/mnt/many/Entry number %04d of many.txt", i);
        ok = same(get(path), path + 10);
    }
    CHECK(ok);
    CHECK(checked());
    CHECK(entries("/mnt/many", NULL, NULL) == 600 && same(get("/mnt/many/ENTRYN~2.TXT"), "Entry number 0001 of many.txt"));
    for (int i = 0; i < 300 && ok; i++) {
        snprintf(path, sizeof path, i % 3 ? "/mnt/many/N%d" : "/mnt/many/a rather longer name than before %d.txt", i);
        ok = vfs_rmdir(path) == 0;
    }
    for (int i = 1; i < 600 && ok; i += 2) {
        snprintf(path, sizeof path, "/mnt/many/Entry number %04d of many.txt", i);
        ok = vfs_unlink(path) == 0;
    }
    CHECK(ok && entries("/mnt/many", NULL, NULL) == 0 && free_clusters() >= grown);
    CHECK(vfs_rmdir("/mnt/many") == 0 && free_clusters() == before);
}

// The root directory of FAT16 has a fixed number of places and cannot grow.
static void test_fixed_root(void)
{
    char path[40];
    int made = 0, err = 0;

    for (; made < 600 && !err; made++) {
        snprintf(path, sizeof path, "/mnt/ROOT%04d", made);
        err = put(path, "r");
        if (err)
            made--;
    }
    CHECK(err == -ENOSPC && made > 300 && made < 512);
    CHECK(vfs_mkdir("/mnt/one more", 0755) == -ENOSPC && vfs_rename("/mnt/d/e", "/mnt/E") == -ENOSPC);
    CHECK(same(get("/mnt/ROOT0000"), "r") && same(get("/mnt/d/e/Deep Down/file"), "at the bottom"));
    // a directory elsewhere is not full
    CHECK(put("/mnt/d/more", "m") == 0 && vfs_unlink("/mnt/d/more") == 0);
    CHECK(checked());
    for (int i = 0; i < made; i++) {
        snprintf(path, sizeof path, "/mnt/root%04d", i);
        CHECK(vfs_unlink(path) == 0);
    }
}

// A volume with no room left: what cannot be done fails and leaves nothing half done.
static void test_full(uint32_t cluster)
{
    struct pimix_stat st;
    uint64_t room = free_clusters();
    char byte = 'x';
    int fd;

    CHECK(put("/mnt/small", "kept") == 0 && vfs_mkdir("/mnt/fulldir", 0755) == 0);
    CHECK(free_clusters() == room - 2);
    // more is asked for than there is, and what there is room for is written
    CHECK(write_pattern("/mnt/filler", (room + 10) * cluster, 3, 100000) == (long long)((room - 2) * cluster));
    CHECK(free_clusters() == 0 && is_pattern("/mnt/filler", (room - 2) * cluster, 3, 65536));
    fd = vfs_open("/mnt/filler", PIMIX_O_WRONLY | PIMIX_O_APPEND, 0);
    CHECK(fd >= 0 && vfs_write(fd, &byte, 1) == -ENOSPC && vfs_close(fd) == 0);
    CHECK(vfs_truncate("/mnt/small", cluster + 1) == -ENOSPC && vfs_stat("/mnt/small", 1, &st) == 0 && st.size == 4);
    CHECK(vfs_mkdir("/mnt/fulldir/sub", 0755) == -ENOSPC && entries("/mnt/fulldir", NULL, NULL) == 0);
    // a new file needs no cluster until it has contents, and a write within a cluster that a
    // file has needs none
    CHECK(put("/mnt/fulldir/empty", "") == 0 && put("/mnt/fulldir/empty", "x") == -ENOSPC);
    CHECK(vfs_stat("/mnt/fulldir/empty", 1, &st) == 0 && st.size == 0);
    fd = vfs_open("/mnt/small", PIMIX_O_WRONLY | PIMIX_O_APPEND, 0);
    CHECK(fd >= 0 && vfs_write(fd, " and more", 9) == 9 && vfs_close(fd) == 0 && same(get("/mnt/small"), "kept and more"));
    // a write far past the end of a file, for which the zeros alone would not fit
    fd = vfs_open("/mnt/small", PIMIX_O_WRONLY, 0);
    CHECK(fd >= 0 && vfs_pwrite(fd, &byte, 1, 10 * cluster) == -ENOSPC && vfs_close(fd) == 0);
    CHECK(vfs_stat("/mnt/small", 1, &st) == 0 && st.size == 13);
    CHECK(checked());
    CHECK(free_clusters() == 0 && same(get("/mnt/small"), "kept and more"));
    CHECK(vfs_unlink("/mnt/filler") == 0 && free_clusters() == room - 2);
    CHECK(vfs_unlink("/mnt/fulldir/empty") == 0 && vfs_rmdir("/mnt/fulldir") == 0 && vfs_unlink("/mnt/small") == 0);
    CHECK(free_clusters() == room);
}

// Files in three directories, written, cut, moved and removed at random, with a copy of what
// each should hold kept here to compare with.
#define MODEL_FILES 18
#define MODEL_MAX   60000u

static const char *const model_names[MODEL_FILES] = {
    "/mnt/t/a",          "/mnt/t/B.TXT",          "/mnt/t/Camel Case.Name",   "/mnt/t/data.bin",
    "/mnt/t/x/long name number one.text", "/mnt/t/x/long name number two.text", "/mnt/t/x/SHORT",
    "/mnt/t/x/short2",   "/mnt/t/x/a.b.c",        "/mnt/t/x/.hidden",         "/mnt/t/y/1",
    "/mnt/t/y/22",       "/mnt/t/y/three hundred and thirty three", "/mnt/t/y/UPPER.low",
    "/mnt/t/y/lower.UPP", "/mnt/t/y/m\xc3\xbcnchen", "/mnt/t/y/z",            "/mnt/t/y/zz",
};
static uint8_t *model_data[MODEL_FILES];
static size_t model_size[MODEL_FILES];
static uint32_t random_state = 12345;

static uint32_t rnd(uint32_t below)
{
    random_state = random_state * 1664525 + 1013904223;
    return (random_state >> 8) % below;
}

static int model_matches(int i)
{
    static uint8_t buf[MODEL_MAX + 1];
    struct pimix_stat st;
    int fd = vfs_open(model_names[i], PIMIX_O_RDONLY, 0);
    long got;

    if (!model_data[i])
        return fd == -ENOENT;
    if (fd < 0)
        return 0;
    got = vfs_read(fd, buf, sizeof buf);
    vfs_fstat(fd, &st);
    vfs_close(fd);
    return got == (long)model_size[i] && st.size == model_size[i] && memcmp(buf, model_data[i], model_size[i]) == 0;
}

static void test_random(int steps)
{
    static uint8_t buf[9000];
    int ok = 1, live = 0;

    CHECK(vfs_mkdir("/mnt/t", 0755) == 0 && vfs_mkdir("/mnt/t/x", 0755) == 0 && vfs_mkdir("/mnt/t/y", 0755) == 0);
    for (int step = 0; step < steps && ok; step++) {
        int i = (int)rnd(MODEL_FILES), j = (int)rnd(MODEL_FILES);

        switch (rnd(8)) {
        case 0:
        case 1:
        case 2: {
            // a write somewhere in the file or past its end
            size_t offset = rnd(MODEL_MAX - sizeof buf), n = 1 + rnd(sizeof buf - 1);
            int fd = vfs_open(model_names[i], PIMIX_O_WRONLY | PIMIX_O_CREAT, 0644);

            for (size_t k = 0; k < n; k++)
                buf[k] = (uint8_t)rnd(256);
            ok = fd >= 0 && vfs_pwrite(fd, buf, n, offset) == (long)n && vfs_close(fd) == 0;
            if (!model_data[i]) {
                model_data[i] = calloc(1, MODEL_MAX);
                model_size[i] = 0;
            }
            if (offset > model_size[i])
                memset(model_data[i] + model_size[i], 0, offset - model_size[i]);
            memcpy(model_data[i] + offset, buf, n);
            if (offset + n > model_size[i])
                model_size[i] = offset + n;
            break;
        }
        case 3:
            if (model_data[i]) {
                size_t size = rnd(MODEL_MAX);

                ok = vfs_truncate(model_names[i], size) == 0;
                if (size > model_size[i])
                    memset(model_data[i] + model_size[i], 0, size - model_size[i]);
                model_size[i] = size;
            } else {
                ok = vfs_truncate(model_names[i], 5) == -ENOENT;
            }
            break;
        case 4:
            ok = vfs_unlink(model_names[i]) == (model_data[i] ? 0 : -ENOENT);
            free(model_data[i]);
            model_data[i] = NULL;
            break;
        case 5:
            ok = vfs_rename(model_names[i], model_names[j]) == (model_data[i] ? 0 : -ENOENT);
            if (model_data[i] && i != j) {
                free(model_data[j]);
                model_data[j] = model_data[i];
                model_size[j] = model_size[i];
                model_data[i] = NULL;
            }
            break;
        default:
            ok = model_matches(i);
            break;
        }
        if (!ok)
            printf("     step %d on %s\n", step, model_names[i]);
        // now and then the volume is put away and taken up again
        if (ok && step % 500 == 499) {
            ok = checked();
            for (int k = 0; k < MODEL_FILES && ok; k++)
                ok = model_matches(k);
        }
    }
    CHECK(ok);
    for (int k = 0; k < MODEL_FILES; k++) {
        CHECK(model_matches(k));
        live += model_data[k] != NULL;
    }
    CHECK(entries("/mnt/t", NULL, NULL) + entries("/mnt/t/x", NULL, NULL) + entries("/mnt/t/y", NULL, NULL) == live + 2);
    for (int k = 0; k < MODEL_FILES; k++) {
        if (model_data[k])
            CHECK(vfs_unlink(model_names[k]) == 0);
        free(model_data[k]);
        model_data[k] = NULL;
    }
    CHECK(vfs_rmdir("/mnt/t/x") == 0 && vfs_rmdir("/mnt/t/y") == 0 && vfs_rmdir("/mnt/t") == 0);
}

// A volume that may not be written is not written, not even to say that it is in use.
static void test_read_only(void)
{
    struct pimix_statfs fs;
    struct pimix_stat st;

    CHECK(put("/mnt/ro", "to be read") == 0 && vfs_umount("/mnt") == 0);
    device_writes = 0;
    CHECK(mount_it(PIMIX_MS_RDONLY) == 0);
    CHECK(same(get("/mnt/ro"), "to be read") && vfs_statfs("/mnt", &fs) == 0 && fs.flags == PIMIX_MS_RDONLY);
    CHECK(same(fs.type, "vfat") && fs.namemax == 255 && fs.bfree > 0 && fs.bfree < fs.blocks);
    CHECK(put("/mnt/ro", "x") == -EROFS && put("/mnt/new", "x") == -EROFS && vfs_mkdir("/mnt/newdir", 0755) == -EROFS);
    CHECK(vfs_unlink("/mnt/ro") == -EROFS && vfs_rename("/mnt/ro", "/mnt/rw") == -EROFS);
    CHECK(vfs_chmod("/mnt/ro", 0444) == -EROFS && vfs_truncate("/mnt/ro", 0) == -EROFS);
    CHECK(entries("/mnt", NULL, NULL) > 0 && vfs_stat("/mnt/ro", 1, &st) == 0 && st.size == 10);
    CHECK(vfs_sync() == 0 && vfs_umount("/mnt") == 0 && device_writes == 0);

    // made one that can be written and one that cannot while it is mounted
    CHECK(mount_it(PIMIX_MS_RDONLY) == 0);
    CHECK(vfs_mount_at("none", "/mnt", NULL, PIMIX_MS_REMOUNT, NULL) == 0 && put("/mnt/ro", "written after all") == 0);
    CHECK(vfs_mount_at("none", "/mnt", NULL, PIMIX_MS_REMOUNT | PIMIX_MS_RDONLY, NULL) == 0);
    CHECK(put("/mnt/ro", "x") == -EROFS && same(get("/mnt/ro"), "written after all"));
    // as it then is on the device, it is in good order
    CHECK(fsck_ok());
    CHECK(vfs_mount_at("none", "/mnt", NULL, PIMIX_MS_REMOUNT, NULL) == 0 && vfs_unlink("/mnt/ro") == 0);
}

// A volume that was in use when the power went is known as one when it is next mounted.
static void test_cut_off(void)
{
    CHECK(put("/mnt/before the cut", "written") == 0 && vfs_sync() == 0);
    memcpy(snapshot, disk, (size_t)disk_sectors * SECTOR_SIZE);
    CHECK(vfs_umount("/mnt") == 0);
    memcpy(disk, snapshot, (size_t)disk_sectors * SECTOR_SIZE);
    blockdev_changed(&ram, disk_sectors);
    logged[0] = 0;
    CHECK(mount_it(PIMIX_MS_RDONLY) == 0 && logged[0] == 0 && vfs_umount("/mnt") == 0);
    CHECK(mount_it(0) == 0 && strstr(logged, "was not unmounted cleanly") != NULL);
    CHECK(same(get("/mnt/before the cut"), "written") && vfs_unlink("/mnt/before the cut") == 0);
    // the count of free clusters that was kept is not believed, and the one given is right
    uint64_t counted = free_clusters();
    logged[0] = 0;
    CHECK(vfs_umount("/mnt") == 0 && mount_it(0) == 0 && strstr(logged, "was not unmounted cleanly") != NULL);
    CHECK(free_clusters() == counted);
    // it stays marked until a check has said that it is in order, which is fsck.fat's to say
    CHECK(vfs_umount("/mnt") == 0 && fsck_finds(1));
    CHECK(repaired());
    logged[0] = 0;
    CHECK(mount_it(0) == 0 && logged[0] == 0 && free_clusters() == counted);
}

// What a power cut leaves while files are made, renamed, moved and deleted. fsck.fat -p, as it is run
// when the system starts, has to put all of it right by itself, and Linux's has to agree; files that
// were not being changed have to be as they were.
static void test_cuts(const char *image, unsigned cuts)
{
    static const char *const names[] = { "/mnt/w/a", "/mnt/w/B.TXT", "/mnt/w/a rather long name.text", "/mnt/w/d/a", "/mnt/w/d/c.c" };
    static uint8_t buf[20000];
    char path[600], command[4000];
    unsigned found = 0;
    int ok = 1;

    if (!load(image))
        return;
    CHECK(mount_it(0) == 0 && put("/mnt/still", "not touched") == 0 && vfs_mkdir("/mnt/w", 0755) == 0);
    CHECK(vfs_mkdir("/mnt/w/d", 0755) == 0 && vfs_sync() == 0);
    memcpy(snapshot, disk, (size_t)disk_sectors * SECTOR_SIZE);
    keeping = 1;
    for (int step = 0; step < 400; step++) {
        const char *one = names[rnd(5)], *other = names[rnd(5)];

        switch (rnd(9)) {
        case 0:
        case 1:
        case 2: {
            int fd = vfs_open(one, PIMIX_O_WRONLY | PIMIX_O_CREAT | (rnd(2) ? PIMIX_O_TRUNC : PIMIX_O_APPEND), 0644);

            if (fd >= 0) {
                vfs_write(fd, buf, 1 + rnd(sizeof buf - 1));
                vfs_close(fd);
            }
            break;
        }
        case 3:
            vfs_unlink(one);
            break;
        case 4:
        case 5:
            vfs_rename(one, other);
            break;
        case 6:
            snprintf(path, sizeof path, "/mnt/w/%ssub %u", rnd(2) ? "d/" : "", rnd(3));
            if (vfs_mkdir(path, 0755) && rnd(2))
                vfs_rmdir(path);
            break;
        case 7:
            snprintf(path, sizeof path, "/mnt/w/%ssub %u", rnd(2) ? "d/" : "", rnd(3));
            snprintf(command, sizeof command, "/mnt/w/%ssub %u", rnd(2) ? "d/" : "", rnd(3));
            vfs_rename(path, command);
            break;
        default:
            vfs_sync();
            break;
        }
    }
    vfs_sync();
    keeping = 0;
    CHECK(vfs_umount("/mnt") == 0 && kept_count > 200);

    for (unsigned i = 0; i < cuts && ok; i++) {
        size_t cut = rnd((uint32_t)kept_count);
        int status;
        FILE *f;

        memcpy(disk, snapshot, (size_t)disk_sectors * SECTOR_SIZE);
        // the write that was cut off may be there in part
        for (size_t w = 0; w <= cut; w++)
            memcpy(disk + (size_t)kept[w].sector * SECTOR_SIZE, kept[w].data,
                   (size_t)(w < cut ? kept[w].count : rnd(kept[w].count + 1)) * SECTOR_SIZE);
        snprintf(path, sizeof path, "%s/cut.img", work);
        f = fopen(path, "wb");
        CHECK(f != NULL);
        fwrite(disk, SECTOR_SIZE, disk_sectors, f);
        fclose(f);
        snprintf(command, sizeof command,
                 "'%s/own-fsck.fat' -p '%s' > '%s/cut.log' 2>&1; s=$?; [ $s -le 1 ] || exit $s; "
                 "'%s/own-fsck.fat' -n -f '%s' >> '%s/cut.log' 2>&1 && fsck.fat -n '%s' >> '%s/cut.log' 2>&1 || exit 9; exit $s",
                 work, path, work, work, path, work, path, work);
        status = system(command) >> 8;
        found += status == 1;
        ok = status <= 1 && load("cut.img") && mount_it(0) == 0 && !strstr(logged, "cleanly") &&
             same(get("/mnt/still"), "not touched") && entries("/mnt/w", NULL, NULL) > 0 && vfs_umount("/mnt") == 0;
        if (!ok) {
            printf("     %s, with the power cut at write %zu of %zu, fsck.fat's status %d:\n", image, cut, kept_count, status);
            fflush(stdout);
            snprintf(command, sizeof command, "cat '%s/cut.log'", work);
            if (system(command))
                printf("     its report could not be shown\n");
        }
    }
    CHECK(ok && found > cuts / 2);
    while (kept_count)
        free(kept[--kept_count].data);
    free(kept);
    kept = NULL;
    kept_room = 0;
}

// When the kernel's memory runs out, or the device cannot be read, a call fails and leaves
// nothing behind.
static void test_failures(void)
{
    struct pimix_stat st;
    long blocks = blocks_live;
    int fd, failed = 0;

    CHECK(vfs_mkdir("/mnt/f", 0755) == 0 && vfs_mkdir("/mnt/f/g", 0755) == 0 && put("/mnt/f/g/file", "found") == 0);
    for (long n = 1; n < 12; n++) {
        fail_at = n;
        fd = vfs_open("/mnt/f/g/file", PIMIX_O_RDONLY, 0);
        fail_at = 0;
        if (fd >= 0)
            CHECK(vfs_close(fd) == 0);
        else
            failed += fd == -ENOMEM || fd == -ENFILE;
        CHECK(blocks_live == blocks);
    }
    CHECK(failed >= 4);
    failed = 0;
    for (long n = 1; n < 12; n++) {
        fail_at = n;
        fd = vfs_open("/mnt/f/g/Made When Memory Was Short", PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_EXCL, 0644);
        fail_at = 0;
        if (fd >= 0) {
            CHECK(vfs_close(fd) == 0 && vfs_unlink("/mnt/f/g/Made When Memory Was Short") == 0);
        } else {
            int err = vfs_stat("/mnt/f/g/Made When Memory Was Short", 1, &st);

            // the file layer may have run out after the file was made; the driver, if it
            // ran out itself, has taken the entry away again
            failed++;
            CHECK(err == -ENOENT || (fd == -ENFILE && err == 0 && vfs_unlink("/mnt/f/g/Made When Memory Was Short") == 0));
        }
        CHECK(blocks_live == blocks);
    }
    CHECK(failed >= 4 && entries("/mnt/f/g", NULL, NULL) == 1);
    CHECK(vfs_umount("/mnt") == 0);
    for (long n = 1; n < 6; n++) {
        long before = blocks_live;

        fail_at = n;
        int err = mount_it(0);
        fail_at = 0;
        CHECK(err == 0 || err == -ENOMEM);
        if (!err)
            CHECK(vfs_umount("/mnt") == 0);
        CHECK(blocks_live == before);
    }

    // with nothing of the volume in the cache, every read of the device fails
    CHECK(write_pattern("/dev/null", 0, 0, 16) == 0 && mount_it(0) == 0);
    CHECK(write_pattern("/mnt/f/big", 600000, 5, 50000) == 600000 && vfs_umount("/mnt") == 0);
    bcache_forget(&ram);
    fail_reads = 1;
    CHECK(mount_it(0) == -EIO);
    fail_reads = 0;
    CHECK(mount_it(0) == 0 && same(get("/mnt/f/g/file"), "found"));
    fail_reads = 1;
    CHECK(!is_pattern("/mnt/f/big", 600000, 5, 4096) && vfs_stat("/mnt/n/alike/same stem file 123.data", 1, &st) == -EIO);
    fail_reads = 0;
    CHECK(is_pattern("/mnt/f/big", 600000, 5, 4096) && vfs_stat("/mnt/n/alike/same stem file 123.data", 1, &st) == 0);

    // a new file goes where the old one was, whose contents are neither read first nor left in it
    CHECK(vfs_unlink("/mnt/f/big") == 0 && vfs_umount("/mnt") == 0);
    bcache_forget(&ram);
    CHECK(mount_it(0) == 0);
    sectors_read = 0;
    CHECK(write_pattern("/mnt/f/big", 300000, 6, 1460) == 300000);
    CHECK(sectors_read < 100);
    CHECK(vfs_umount("/mnt") == 0);
    bcache_forget(&ram);
    CHECK(mount_it(0) == 0 && is_pattern("/mnt/f/big", 300000, 6, 4096));
    fd = vfs_open("/mnt/f/big", PIMIX_O_WRONLY, 0);
    int64_t at = 309000;
    CHECK(vfs_lseek(fd, &at, SEEK_SET) == 0 && vfs_write(fd, "end", 3) == 3 && vfs_close(fd) == 0);
    CHECK(vfs_umount("/mnt") == 0);
    bcache_forget(&ram);
    CHECK(mount_it(0) == 0);
    static uint8_t tail[9100];
    fd = vfs_open("/mnt/f/big", PIMIX_O_RDONLY, 0);
    at = 300000;
    CHECK(vfs_lseek(fd, &at, SEEK_SET) == 0 && vfs_read(fd, tail, sizeof tail) == 9003 && vfs_close(fd) == 0);
    unsigned not_zero = 0;
    for (unsigned i = 0; i < 9000; i++)
        not_zero += tail[i] != 0;
    CHECK(not_zero == 0 && memcmp(tail + 9000, "end", 3) == 0);
    CHECK(vfs_unlink("/mnt/f/big") == 0 && vfs_unlink("/mnt/f/g/file") == 0 && vfs_rmdir("/mnt/f/g") == 0);
    CHECK(vfs_rmdir("/mnt/f") == 0);
    CHECK(checked());
}

// Everything, on a volume that is mounted and empty but for what earlier calls left.
static void whole_suite(int fat16)
{
    struct pimix_statfs fs;
    long blocks = blocks_live;
    uint32_t cluster;

    CHECK(vfs_statfs("/mnt", &fs) == 0 && same(fs.type, "vfat") && fs.flags == 0);
    cluster = fs.bsize;
    test_names();
    test_directories();
    test_rename();
    test_contents(cluster);
    test_attributes();
    test_many();
    if (fat16)
        test_fixed_root();
    test_random(2500);
    test_failures();
    test_read_only();
    test_full(cluster);
    test_cut_off();
    CHECK(checked());
    // nothing is kept in memory for a volume but what was there when it was mounted
    CHECK(blocks_live == blocks);
}

static void test_volume(const char *image, int fat16)
{
    long blocks = blocks_live;

    if (!load(image)) {
        CHECK(!"an image is missing");
        return;
    }
    device = "/dev/ram0";
    volume_start = 0;
    CHECK(fsck_ok());
    CHECK(mount_it(0) == 0);
    whole_suite(fat16);
    CHECK(vfs_umount("/mnt") == 0 && fsck_ok());
    CHECK(blocks_live == blocks);
    if (!fat16) {
        // FAT32's count of free clusters, where the volume came without one or with one that
        // is wrong: neither is believed, and a volume without one is given one
        uint8_t *info = disk + (size_t)(disk[48] + disk[49] * 256) * SECTOR_SIZE;
        uint32_t right;

        memcpy(&right, info + 488, 4);
        memset(info + 488, 0xff, 4);
        blockdev_changed(&ram, disk_sectors);
        CHECK(mount_it(0) == 0 && put("/mnt/counted", "x") == 0 && vfs_umount("/mnt") == 0 && fsck_ok());
        CHECK(memcmp(info + 488, &(uint32_t){ right - 1 }, 4) == 0);
        memset(info + 488, 0, 4);
        blockdev_changed(&ram, disk_sectors);
        CHECK(mount_it(0) == 0 && put("/mnt/room", "x") == 0 && vfs_umount("/mnt") == 0 && fsck_ok());
        CHECK(mount_it(0) == 0 && free_clusters() == right - 2 && vfs_umount("/mnt") == 0);
    }
}

// Clusters of 16 KB, which the cache holds in four pieces each, on a volume where they do
// not begin where the cache's pieces do.
static void test_large_clusters(const char *image)
{
    struct pimix_statfs fs;
    uint64_t before;

    if (!load(image)) {
        CHECK(!"an image is missing");
        return;
    }
    device = "/dev/ram0";
    volume_start = 0;
    CHECK(mount_it(0) == 0 && vfs_statfs("/mnt", &fs) == 0 && fs.bsize == 16384);
    before = fs.bfree;
    test_contents(fs.bsize);
    test_directories();
    test_random(1500);
    // a file of several megabytes, and one that is mostly a hole
    CHECK(write_pattern("/mnt/big", 5000001, 9, 30000) == 5000001 && is_pattern("/mnt/big", 5000001, 9, 100000));
    int fd = vfs_open("/mnt/hole", PIMIX_O_RDWR | PIMIX_O_CREAT, 0644);
    char end[4];
    CHECK(fd >= 0 && vfs_pwrite(fd, "end", 3, 3000000) == 3 && vfs_pread(fd, end, 4, 2999999) == 4);
    CHECK(memcmp(end, "\0end", 4) == 0 && vfs_close(fd) == 0);
    CHECK(checked());
    CHECK(is_pattern("/mnt/big", 5000001, 9, 4096) && vfs_unlink("/mnt/big") == 0 && vfs_unlink("/mnt/hole") == 0);
    CHECK(vfs_statfs("/mnt", &fs) == 0 && fs.bfree < before);
    CHECK(vfs_umount("/mnt") == 0 && fsck_ok());
}

// A card as the simulator's tool makes it: a partition table, and a FAT32 volume with files
// that were put there by something other than this driver.
static void test_card(const char *image)
{
    struct pimix_stat st;

    if (!load(image)) {
        printf("fat: no card image, so files written by another system were not read\n");
        return;
    }
    CHECK(parts[0].sectors > 0 && parts[0].type == 0x0c);
    device = "/dev/ram0p1";
    volume_start = parts[0].start;
    CHECK(fsck_ok());
    // the whole card is no volume, and its first partition is one
    CHECK(vfs_mount_at("/dev/ram0", "/mnt", NULL, 0, NULL) == -EINVAL);
    CHECK(vfs_mount_at("/dev/ram0", "/mnt", "vfat", 0, NULL) == -EINVAL);
    CHECK(mount_it(0) == 0);
    CHECK(same(get("/mnt/hello.txt"), "hello\n") && same(get("/mnt/A long file name.text"), "long\n"));
    CHECK(same(get("/mnt/sub/inner.c"), "x\n") && same(get("/mnt/SUB/INNER.C"), "x\n"));
    CHECK(listed("/mnt", "A long file name.text") && listed("/mnt", "hello.txt") && listed("/mnt", "sub"));
    CHECK(is_pattern("/mnt/sub/pattern.bin", 200000, 4, 4096));
    CHECK(vfs_stat("/mnt/hello.txt", 1, &st) == 0 && st.size == 6 && st.mtime.sec > 1000000000);
    CHECK(vfs_chdir("/mnt/sub") == 0 && same(cwd(), "/mnt/sub") && vfs_chdir("/") == 0);
    CHECK(put("/mnt/sub/Added Here.txt", "added") == 0 && vfs_unlink("/mnt/hello.txt") == 0);
    CHECK(vfs_rename("/mnt/sub", "/mnt/Renamed Directory") == 0);
    CHECK(checked());
    CHECK(same(get("/mnt/renamed directory/added here.TXT"), "added"));
    CHECK(is_pattern("/mnt/Renamed Directory/pattern.bin", 200000, 4, 65536));
    // the root of FAT32 is a chain of clusters like any directory, and grows as one does
    test_many();
    test_random(1000);
    CHECK(vfs_umount("/mnt") == 0 && fsck_ok());
}

static void slot(uint8_t *e, const char *name, uint8_t attr, uint8_t nt_case, uint32_t first, uint32_t size)
{
    memset(e, 0, 32);
    memcpy(e, name, 11);
    e[11] = attr;
    e[12] = nt_case;
    // a date that is one: the first of January 2020
    e[16] = e[18] = e[24] = 0x21;
    e[17] = e[19] = e[25] = 0x50;
    e[20] = (uint8_t)(first >> 16);
    e[21] = (uint8_t)(first >> 24);
    e[26] = (uint8_t)first;
    e[27] = (uint8_t)(first >> 8);
    e[28] = (uint8_t)size;
    e[29] = (uint8_t)(size >> 8);
    e[30] = (uint8_t)(size >> 16);
    e[31] = (uint8_t)(size >> 24);
}

// Entries as other systems leave them, put into the root directory of FAT16 by hand: names
// that have no long form, with letters of code page 437 and with the marks for small letters;
// a label; a removed entry; parts of long names that belong to nothing; and a directory whose
// unused places were never cleared.
static void test_foreign_entries(const char *image)
{
    struct pimix_stat st;
    uint8_t *root, part[32];
    char buf[8];
    int fd;

    CHECK(load(image));
    device = "/dev/ram0";
    volume_start = 0;
    root = disk + (size_t)(disk[14] + disk[15] * 256 + disk[16] * (disk[22] + disk[23] * 256)) * SECTOR_SIZE;
    slot(root, "PIMIX TEST ", 0x08, 0, 0, 0);
    // the label is kept in the first sector as well
    memcpy(disk + 43, "PIMIX TEST ", 11);
    slot(root + 32, "CAF\x90    TXT", 0x20, 0, 0, 0);
    slot(root + 64, "LOWER   TXT", 0x20, 0x18, 0, 0);
    slot(root + 96, "HALF    TXT", 0x20, 0x08, 0, 0);
    slot(root + 128, "\xe5ONE    TXT", 0x20, 0, 0, 0);
    slot(root + 160, "KEPT       ", 0x20, 0, 0, 0);
    memset(root + 192, 0, 32);
    memset(root + 224, 'G', 32 * 20);
    CHECK(mount_it(0) == 0 && entries("/mnt", NULL, NULL) == 4);
    CHECK(listed("/mnt", "CAF\xc3\x89.TXT") && listed("/mnt", "lower.txt") && listed("/mnt", "half.TXT") && listed("/mnt", "KEPT"));
    CHECK(same(get("/mnt/caf\xc3\xa9.txt"), "") && same(get("/mnt/LOWER.TXT"), "") && same(get("/mnt/Half.txt"), ""));
    CHECK(vfs_stat("/mnt/kept", 1, &st) == 0 && st.mtime.sec == 1577836800 && st.atime.sec == 1577836800);
    CHECK(vfs_open("/mnt/Caf\xc3\xa9.txt", PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_EXCL, 0644) == -EEXIST);
    // a new entry that needs three places goes where the entries ended, and what lay beyond
    // that does not become entries; one that needs a single place takes the one that was freed
    CHECK(put("/mnt/A New Long Name.txt", "new") == 0 && entries("/mnt", NULL, NULL) == 5);
    CHECK(put("/mnt/SHORT", "short") == 0 && entries("/mnt", NULL, NULL) == 6 && root[128] == 0xe5);
    CHECK(vfs_mkdir("/mnt/Directory With A Long Name", 0755) == 0 && entries("/mnt", NULL, NULL) == 7);
    CHECK(vfs_umount("/mnt") == 0 && memcmp(root + 128, "SHORT      ", 11) == 0);
    // the two long names took three places each from where the entries ended, and the end is
    // marked after them; fsck.fat reads on past that mark, so what follows is cleared for it
    CHECK(root[192] == 0x42 && root[192 + 5 * 32] != 0 && root[192 + 6 * 32] == 0 && root[192 + 7 * 32] == 'G');
    memset(root + 192 + 6 * 32, 0, 32 * 20);
    CHECK(fsck_ok());

    // Parts of long names with no entry of their own, or with the wrong sum or number for the
    // entry that follows, are not names: that entry is known by its short name.
    CHECK(load(image));
    root = disk + (size_t)(disk[14] + disk[15] * 256 + disk[16] * (disk[22] + disk[23] * 256)) * SECTOR_SIZE;
    memset(part, 0xff, 32);
    part[0] = 0x41;
    part[1] = 'x';
    part[2] = part[3] = part[4] = 0;
    part[11] = 0x0f;
    part[12] = part[26] = part[27] = 0;
    part[13] = 0x77;
    memcpy(root, part, 32);
    slot(root + 32, "WRONGSUMTXT", 0x20, 0, 0, 0);
    part[0] = 0x02;
    memcpy(root + 64, part, 32);
    slot(root + 96, "NOSTART TXT", 0x20, 0, 0, 0);
    part[0] = 0x41;
    memcpy(root + 128, part, 32);
    slot(root + 160, "\x05" "IGMA   DAT", 0x20, 0, 0, 0);
    // a file whose first cluster the volume does not have
    slot(root + 192, "BADFILE    ", 0x20, 0, 0xfff0, 1000);
    CHECK(mount_it(0) == 0 && entries("/mnt", NULL, NULL) == 4);
    CHECK(listed("/mnt", "WRONGSUM.TXT") && listed("/mnt", "NOSTART.TXT") && listed("/mnt", "\xcf\x83IGMA.DAT"));
    CHECK(same(get("/mnt/\xcf\x83igma.dat"), "") && put("/mnt/wrongsum.txt", "written") == 0);
    logged[0] = 0;
    fd = vfs_open("/mnt/badfile", PIMIX_O_RDONLY, 0);
    CHECK(fd >= 0 && vfs_read(fd, buf, sizeof buf) == -EIO && vfs_close(fd) == 0);
    // nothing more is written to a volume on which that was found
    CHECK(strstr(logged, "read-only") != NULL && put("/mnt/more", "x") == -EROFS);
    CHECK(vfs_mount_at("none", "/mnt", NULL, PIMIX_MS_REMOUNT, NULL) == -EROFS);
    CHECK(same(get("/mnt/WRONGSUM.TXT"), "written") && vfs_umount("/mnt") == 0);
}

// What is not a FAT volume is not taken for one.
static void test_not_fat(const char *image)
{
    static const struct {
        unsigned at;
        uint8_t value;
    } spoiled[] = {
        { 510, 0 }, { 0, 0 }, { 11, 1 }, { 13, 3 }, { 13, 0 }, { 14, 0 }, { 16, 0 }, { 21, 0x10 }, { 22, 0 }, { 19, 1 },
    };
    uint8_t kept;

    CHECK(load(image));
    for (unsigned i = 0; i < sizeof spoiled / sizeof spoiled[0]; i++) {
        kept = disk[spoiled[i].at];
        disk[spoiled[i].at] = spoiled[i].value;
        if (spoiled[i].at == 19)
            disk[20] = 0;
        blockdev_changed(&ram, disk_sectors);
        CHECK(vfs_mount_at("/dev/ram0", "/mnt", NULL, 0, NULL) == -EINVAL);
        disk[spoiled[i].at] = kept;
    }
    CHECK(load(image));
    // a volume that says it is larger than its device
    blockdev_changed(&ram, disk_sectors - 100);
    logged[0] = 0;
    CHECK(vfs_mount_at("/dev/ram0", "/mnt", "vfat", 0, NULL) == -ENOTSUP && strstr(logged, "larger than the device"));
    memset(disk, 0, 4096);
    blockdev_changed(&ram, disk_sectors);
    CHECK(vfs_mount_at("/dev/ram0", "/mnt", NULL, 0, NULL) == -EINVAL);
}

int main(int argc, char **argv)
{
    void *memory = aligned_alloc(PMEM_PAGE_SIZE, PAGES * PMEM_PAGE_SIZE);
    long live;

    if (argc < 3) {
        printf("usage: test_fat BOOT-ARCHIVE DIRECTORY-OF-IMAGES\n");
        return 2;
    }
    work = argv[2];
    disk = malloc(DISK_MAX);
    snapshot = malloc(DISK_MAX);
    pmem_init((uintptr_t)memory, PAGES * PMEM_PAGE_SIZE);
    vfs_init();
    CHECK(vfs_mount(tmpfs_create(), "/") == 0);
    CHECK(dev_init() == 0);
    CHECK(bcache_init() == 0);
    CHECK(blockdev_register(&ram) == 0);
    CHECK(vfs_register_fs(&tmpfs_type) == 0 && vfs_register_fs(&fat_type) == 0);
    CHECK(vfs_mkdir("/mnt", 0755) == 0);
    live = blocks_live;

    test_volume("fat16.img", 1);
    test_volume("fat32.img", 0);
    test_large_clusters("fat16big.img");
    test_volume("own16.img", 1);
    test_volume("own32.img", 0);
    test_card("card.img");
    test_foreign_entries("fat16.img");
    // more of them for a closer look
    const char *cuts = getenv("FAT_CUTS");

    test_cuts("fat16.img", cuts ? (unsigned)atoi(cuts) : 40);
    test_cuts("fat32.img", cuts ? (unsigned)atoi(cuts) : 25);
    test_not_fat("fat16.img");
    CHECK(blocks_live == live);
    blockdev_changed(&ram, 0);
    free(memory);
    free(disk);
    free(snapshot);
    return check_result("fat");
}
