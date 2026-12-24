// The file layer, with the in-memory file system, devices, pipes and the boot archive, run
// against memory from this machine; argv[1] is an archive made by tools/mkbootfs.

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "check.h"
#include "fs_stubs.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/pmem.h"
#include "core/sched.h"
#include "fs/bootfs.h"
#include "fs/dev.h"
#include "fs/logdev.h"
#include "board.h"
#include "fs/pipe.h"
#include "fs/tmpfs.h"
#include "fs/vfs.h"

#define PAGES 512u

// Helpers.

static int put(const char *path, const char *text)
{
    int fd = vfs_open(path, PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_TRUNC, 0644);

    if (fd < 0)
        return fd;
    long n = vfs_write(fd, text, strlen(text));
    vfs_close(fd);
    return n == (long)strlen(text) ? 0 : -1;
}

// Reads a whole file as a string into a buffer that is used again by the next call.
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

static uint32_t mode_of(const char *path)
{
    struct pimix_stat st;

    return vfs_stat(path, 0, &st) == 0 ? st.mode : 0;
}

// The names in a directory other than "." and "..", sorted and joined with spaces, read
// through a buffer of the given size.
static const char *names(const char *path, size_t bufsize)
{
    static char out[1024];
    char *list[64];
    int count = 0, dots = 0;
    int fd = vfs_open(path, PIMIX_O_RDONLY | PIMIX_O_DIRECTORY, 0);

    out[0] = 0;
    if (fd < 0) {
        snprintf(out, sizeof out, "<error %d>", fd);
        return out;
    }
    char *buf = malloc(bufsize);
    for (;;) {
        long got = vfs_getdents(fd, buf, bufsize);

        if (got <= 0) {
            CHECK(got == 0);
            break;
        }
        for (long at = 0; at < got;) {
            struct pimix_dirent *d = (struct pimix_dirent *)(buf + at);

            CHECK(d->reclen >= 8 && d->reclen % 4 == 0 && at + d->reclen <= got);
            if (strcmp(d->name, ".") == 0 || strcmp(d->name, "..") == 0)
                dots++;
            else if (count < 64)
                list[count++] = strdup(d->name);
            at += d->reclen;
        }
    }
    free(buf);
    vfs_close(fd);
    CHECK(dots == 2);

    for (int i = 0; i < count; i++)
        for (int j = i + 1; j < count; j++)
            if (strcmp(list[i], list[j]) > 0) {
                char *t = list[i];
                list[i] = list[j];
                list[j] = t;
            }
    for (int i = 0; i < count; i++) {
        snprintf(out + strlen(out), sizeof out - strlen(out), "%s%s", i ? " " : "", list[i]);
        free(list[i]);
    }
    return out;
}

static int same(const char *a, const char *b)
{
    if (strcmp(a, b) != 0)
        printf("     got \"%s\", expected \"%s\"\n", a, b);
    return strcmp(a, b) == 0;
}

static const char *cwd(void)
{
    static char buf[PIMIX_PATH_MAX];
    long n = vfs_getcwd(buf, sizeof buf);

    if (n < 0)
        snprintf(buf, sizeof buf, "<error %ld>", n);
    return buf;
}

// The tests.

static void test_directories(void)
{
    struct pimix_stat st;

    CHECK(vfs_mkdir("/a", 0777) == 0);
    CHECK(vfs_mkdir("/a/b", 0700) == 0);
    CHECK(vfs_mkdir("/a", 0777) == -EEXIST);
    CHECK(vfs_mkdir("/missing/x", 0777) == -ENOENT);
    CHECK(vfs_mkdir("/", 0777) == -EEXIST);
    CHECK(vfs_mkdir("/a/.", 0777) == -EEXIST);
    CHECK(vfs_mkdir("", 0777) == -ENOENT);
    // the umask takes away from the mode asked for
    CHECK(mode_of("/a") == (S_IFDIR | 0755));
    CHECK(mode_of("/a/b") == (S_IFDIR | 0700));
    CHECK(mode_of("/a/b/") == (S_IFDIR | 0700));
    CHECK(mode_of("//a///b//") == (S_IFDIR | 0700));
    CHECK(mode_of("/a/./b/../b/.") == (S_IFDIR | 0700));
    CHECK(mode_of("/../../a") == (S_IFDIR | 0755));

    // a directory has a link from its parent, one from itself, and one from each directory in it
    CHECK(vfs_stat("/a", 1, &st) == 0 && st.nlink == 3);
    CHECK(vfs_stat("/a/b", 1, &st) == 0 && st.nlink == 2);

    CHECK(put("/a/file", "x") == 0);
    CHECK(vfs_mkdir("/a/file/x", 0777) == -ENOTDIR);
    CHECK(vfs_stat("/a/file/", 1, &st) == -ENOTDIR);
    CHECK(vfs_stat("/a/file/.", 1, &st) == -ENOTDIR);

    CHECK(vfs_rmdir("/a") == -ENOTEMPTY);
    CHECK(vfs_rmdir("/a/file") == -ENOTDIR);
    CHECK(vfs_unlink("/a/b") == -EISDIR);
    CHECK(vfs_rmdir("/a/b/.") == -EINVAL);
    CHECK(vfs_rmdir("/a/b/..") == -ENOTEMPTY);
    CHECK(vfs_rmdir("/") == -EBUSY);
    CHECK(vfs_unlink("/a/file/") == -ENOTDIR);
    CHECK(vfs_unlink("/a/file") == 0);
    CHECK(vfs_unlink("/a/file") == -ENOENT);
    CHECK(vfs_rmdir("/a/b/") == 0);
    CHECK(vfs_stat("/a", 1, &st) == 0 && st.nlink == 2);
    CHECK(vfs_rmdir("/a") == 0);
    CHECK(vfs_stat("/a", 1, &st) == -ENOENT);

    char longname[PIMIX_NAME_MAX + 3] = "/";
    memset(longname + 1, 'n', PIMIX_NAME_MAX + 1);
    CHECK(vfs_mkdir(longname, 0777) == -ENAMETOOLONG);
    longname[PIMIX_NAME_MAX + 1] = 0;
    CHECK(vfs_mkdir(longname, 0777) == 0);
    CHECK(vfs_rmdir(longname) == 0);

    char *longpath = malloc(PIMIX_PATH_MAX + 8);
    memset(longpath, '/', PIMIX_PATH_MAX + 7);
    longpath[PIMIX_PATH_MAX + 7] = 0;
    CHECK(vfs_stat(longpath, 1, &st) == -ENAMETOOLONG);
    longpath[PIMIX_PATH_MAX - 1] = 0;
    CHECK(vfs_stat(longpath, 1, &st) == 0);
    free(longpath);
}

static void test_files(void)
{
    struct pimix_stat st;
    char buf[64];
    int64_t off;

    CHECK(vfs_open("/f", PIMIX_O_RDONLY, 0) == -ENOENT);
    int fd = vfs_open("/f", PIMIX_O_RDWR | PIMIX_O_CREAT, 0666);
    CHECK(fd == 0);
    CHECK(mode_of("/f") == (S_IFREG | 0644));
    CHECK(vfs_open("/f", PIMIX_O_RDWR | PIMIX_O_CREAT | PIMIX_O_EXCL, 0666) == -EEXIST);
    CHECK(vfs_open("/f/", PIMIX_O_RDONLY, 0) == -ENOTDIR);
    CHECK(vfs_open("/newdir/", PIMIX_O_WRONLY | PIMIX_O_CREAT, 0666) == -EISDIR);
    CHECK(vfs_open("/", PIMIX_O_WRONLY, 0) == -EISDIR);
    CHECK(vfs_open("/", PIMIX_O_RDONLY | PIMIX_O_CREAT | PIMIX_O_EXCL, 0) == -EEXIST);
    CHECK(vfs_open("/f", PIMIX_O_RDONLY | PIMIX_O_DIRECTORY, 0) == -ENOTDIR);

    CHECK(vfs_write(fd, "hello, world", 12) == 12);
    CHECK(vfs_read(fd, buf, sizeof buf) == 0);
    off = 0;
    CHECK(vfs_lseek(fd, &off, 0) == 0 && off == 0);
    CHECK(vfs_read(fd, buf, 5) == 5 && memcmp(buf, "hello", 5) == 0);
    off = 2;
    CHECK(vfs_lseek(fd, &off, 1) == 0 && off == 7);
    CHECK(vfs_read(fd, buf, sizeof buf) == 5 && memcmp(buf, "world", 5) == 0);
    off = -5;
    CHECK(vfs_lseek(fd, &off, 2) == 0 && off == 7);
    off = -8;
    CHECK(vfs_lseek(fd, &off, 1) == -EINVAL);
    off = 0;
    CHECK(vfs_lseek(fd, &off, 9) == -EINVAL);
    CHECK(vfs_fstat(fd, &st) == 0 && st.size == 12 && st.nlink == 1 && st.ino != 0);

    CHECK(vfs_pread(fd, buf, 4, 3) == 4 && memcmp(buf, "lo, ", 4) == 0);
    CHECK(vfs_pwrite(fd, "J", 1, 0) == 1);
    off = 0;
    CHECK(vfs_lseek(fd, &off, 1) == 0 && off == 7);
    CHECK(same(get("/f"), "Jello, world"));

    // what lies between the old end of a file and a write beyond it reads as zeros
    CHECK(vfs_pwrite(fd, "end", 3, 10000) == 3);
    CHECK(vfs_fstat(fd, &st) == 0 && st.size == 10003);
    memset(buf, 'x', sizeof buf);
    CHECK(vfs_pread(fd, buf, 8, 4092) == 8 && memcmp(buf, "\0\0\0\0\0\0\0\0", 8) == 0);
    CHECK(vfs_pread(fd, buf, 8, 9998) == 5 && memcmp(buf, "\0\0end", 5) == 0);
    CHECK(vfs_pread(fd, buf, 8, 10003) == 0);
    CHECK(vfs_pread(fd, buf, 8, 20000) == 0);

    // shrinking drops what was beyond the new end, so that growing again shows zeros there
    CHECK(vfs_ftruncate(fd, 5) == 0);
    CHECK(same(get("/f"), "Jello"));
    CHECK(vfs_truncate("/f", 8) == 0);
    CHECK(vfs_pread(fd, buf, 16, 0) == 8 && memcmp(buf, "Jello\0\0\0", 8) == 0);
    CHECK(vfs_truncate("/f", 0x80000000ull) == -EFBIG);
    CHECK(vfs_pwrite(fd, "x", 1, 0x7fffffff) == -EFBIG);
    CHECK(vfs_truncate("/", 0) == -EISDIR);
    CHECK(vfs_close(fd) == 0);
    CHECK(vfs_close(fd) == -EBADF);
    CHECK(vfs_read(fd, buf, 1) == -EBADF);

    // a file opened for appending is always written at its end
    fd = vfs_open("/f", PIMIX_O_WRONLY | PIMIX_O_APPEND, 0);
    off = 0;
    CHECK(vfs_lseek(fd, &off, 0) == 0);
    CHECK(vfs_write(fd, "!", 1) == 1);
    CHECK(vfs_read(fd, buf, 1) == -EBADF);
    CHECK(vfs_ftruncate(fd, 9) == 0);
    vfs_close(fd);
    CHECK(vfs_stat("/f", 1, &st) == 0 && st.size == 9);

    fd = vfs_open("/f", PIMIX_O_RDONLY, 0);
    CHECK(vfs_write(fd, "x", 1) == -EBADF);
    CHECK(vfs_ftruncate(fd, 0) == -EBADF);
    vfs_close(fd);
    // opening to read never empties a file, whatever else is asked
    fd = vfs_open("/f", PIMIX_O_RDONLY | PIMIX_O_TRUNC, 0);
    vfs_close(fd);
    CHECK(vfs_stat("/f", 1, &st) == 0 && st.size == 9);
    fd = vfs_open("/f", PIMIX_O_WRONLY | PIMIX_O_TRUNC, 0);
    vfs_close(fd);
    CHECK(vfs_stat("/f", 1, &st) == 0 && st.size == 0);

    // a larger file, written and read back in pieces that do not line up with pages
    size_t free_before = pmem_free_pages();
    enum { BIG = 150000 };
    uint8_t *data = malloc(BIG), *back = malloc(BIG);
    for (size_t i = 0; i < BIG; i++)
        data[i] = (uint8_t)(i * 7 + i / 251);
    fd = vfs_open("/big", PIMIX_O_RDWR | PIMIX_O_CREAT, 0600);
    for (size_t done = 0, step = 1; done < BIG; step = step * 3 % 4999 + 1) {
        size_t n = BIG - done < step ? BIG - done : step;

        CHECK(vfs_write(fd, data + done, n) == (long)n);
        done += n;
    }
    off = 0;
    vfs_lseek(fd, &off, 0);
    for (size_t done = 0, step = 5000; done < BIG; step = step * 5 % 7919 + 1) {
        size_t n = BIG - done < step ? BIG - done : step;

        CHECK(vfs_read(fd, back + done, n) == (long)n);
        done += n;
    }
    CHECK(memcmp(data, back, BIG) == 0);
    CHECK(pmem_free_pages() == free_before - (BIG + 4095) / 4096);

    // a file that has been removed lasts for as long as something has it open
    CHECK(vfs_unlink("/big") == 0);
    CHECK(vfs_stat("/big", 1, &st) == -ENOENT);
    CHECK(vfs_fstat(fd, &st) == 0 && st.nlink == 0 && st.size == BIG);
    CHECK(vfs_pread(fd, back, 100, 140000) == 100 && memcmp(back, data + 140000, 100) == 0);
    CHECK(pmem_free_pages() < free_before);
    vfs_close(fd);
    CHECK(pmem_free_pages() == free_before);
    free(data);
    free(back);

    CHECK(vfs_chmod("/f", 04755) == 0 && mode_of("/f") == (S_IFREG | 04755));
    CHECK(vfs_chown("/f", 5, UINT32_MAX) == 0 && vfs_chown("/f", UINT32_MAX, 6) == 0);
    CHECK(vfs_stat("/f", 1, &st) == 0 && st.uid == 5 && st.gid == 6);
    struct pimix_timespec times[2] = { { .sec = 1000 }, { .sec = 2000 } };
    CHECK(vfs_utimens("/f", times) == 0);
    CHECK(vfs_stat("/f", 1, &st) == 0 && st.atime.sec == 1000 && st.mtime.sec == 2000);
    CHECK(vfs_access("/f", 1) == 0);
    CHECK(vfs_chmod("/f", 0644) == 0 && vfs_access("/f", 1) == -EACCES && vfs_access("/f", 6) == 0);
    CHECK(vfs_access("/nothing", 0) == -ENOENT);
    CHECK(vfs_unlink("/f") == 0);
}

static void test_links(void)
{
    struct pimix_stat st, st2;
    char buf[64];

    CHECK(vfs_mkdir("/d", 0755) == 0 && vfs_mkdir("/d/sub", 0755) == 0);
    CHECK(put("/d/file", "contents") == 0);

    CHECK(vfs_link("/d/file", "/d/other") == 0);
    CHECK(vfs_link("/d/file", "/d/other") == -EEXIST);
    CHECK(vfs_link("/d/sub", "/d/sub2") == -EPERM);
    CHECK(vfs_link("/d/none", "/d/x") == -ENOENT);
    CHECK(vfs_link("/d/file", "/dev/x") == -EXDEV);
    CHECK(vfs_stat("/d/file", 1, &st) == 0 && vfs_stat("/d/other", 1, &st2) == 0);
    CHECK(st.ino == st2.ino && st.nlink == 2);
    CHECK(vfs_unlink("/d/file") == 0);
    CHECK(same(get("/d/other"), "contents"));
    CHECK(vfs_stat("/d/other", 1, &st) == 0 && st.nlink == 1);
    CHECK(vfs_rename("/d/other", "/d/file") == 0);

    CHECK(vfs_symlink("file", "/d/rel") == 0);
    CHECK(vfs_symlink("/d/file", "/d/abs") == 0);
    CHECK(vfs_symlink("rel", "/d/chain") == 0);
    CHECK(vfs_symlink("nowhere", "/d/dangling") == 0);
    CHECK(vfs_symlink("loop", "/d/loop") == 0);
    CHECK(vfs_symlink("../sub", "/d/sub/up") == 0);
    CHECK(vfs_symlink("/d/sub", "/d/tosub") == 0);
    CHECK(vfs_symlink("x", "/d/rel") == -EEXIST);
    CHECK(vfs_symlink("", "/d/empty") == -ENOENT);

    CHECK(same(get("/d/rel"), "contents"));
    CHECK(same(get("/d/abs"), "contents"));
    CHECK(same(get("/d/chain"), "contents"));
    CHECK(vfs_open("/d/dangling", PIMIX_O_RDONLY, 0) == -ENOENT);
    CHECK(vfs_open("/d/loop", PIMIX_O_RDONLY, 0) == -ELOOP);
    CHECK(vfs_open("/d/rel", PIMIX_O_RDONLY | PIMIX_O_NOFOLLOW, 0) == -ELOOP);
    CHECK(vfs_stat("/d/loop", 1, &st) == -ELOOP);
    CHECK(vfs_stat("/d/loop", 0, &st) == 0 && S_ISLNK(st.mode) && st.size == 4);
    CHECK(vfs_stat("/d/rel", 0, &st) == 0 && S_ISLNK(st.mode));
    CHECK(vfs_stat("/d/rel", 1, &st) == 0 && S_ISREG(st.mode) && st.size == 8);
    CHECK(vfs_stat("/d/rel/", 1, &st) == -ENOTDIR);

    CHECK(vfs_readlink("/d/abs", buf, sizeof buf) == 7 && memcmp(buf, "/d/file", 7) == 0);
    CHECK(vfs_readlink("/d/abs", buf, 3) == 3 && memcmp(buf, "/d/", 3) == 0);
    CHECK(vfs_readlink("/d/file", buf, sizeof buf) == -EINVAL);

    // links to directories are followed in the middle of a path, and at its end before a slash
    CHECK(put("/d/sub/inner", "deep") == 0);
    CHECK(same(get("/d/tosub/inner"), "deep"));
    CHECK(same(get("/d/sub/up/up/up/inner"), "deep"));
    CHECK(vfs_stat("/d/tosub", 0, &st) == 0 && S_ISLNK(st.mode));
    CHECK(vfs_stat("/d/tosub/", 0, &st) == 0 && S_ISDIR(st.mode));
    CHECK(same(names("/d/tosub", 256), "inner up"));
    // creating through a link that leads nowhere makes the file it points to, unless the
    // caller insists on making the file itself
    CHECK(vfs_open("/d/dangling", PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_EXCL, 0644) == -EEXIST);
    CHECK(vfs_open("/d/dangling", PIMIX_O_WRONLY | PIMIX_O_CREAT | PIMIX_O_NOFOLLOW, 0644) == -ELOOP);
    CHECK(vfs_open("/d/loop", PIMIX_O_WRONLY | PIMIX_O_CREAT, 0644) == -ELOOP);
    CHECK(put("/d/dangling", "made") == 0);
    CHECK(same(get("/d/nowhere"), "made"));
    CHECK(put("/d/chain", "through two links") == 0 && same(get("/d/file"), "through two links"));
    CHECK(put("/d/file", "contents") == 0);
    // and removing a link leaves what it pointed to
    CHECK(vfs_unlink("/d/rel") == 0);
    CHECK(same(get("/d/file"), "contents"));
    CHECK(vfs_rmdir("/d/tosub") == -ENOTDIR);

    CHECK(same(names("/d", 256), "abs chain dangling file loop nowhere sub tosub"));
    for (const char *const *p = (const char *const[]){ "/d/abs", "/d/chain", "/d/dangling", "/d/file", "/d/loop",
                                                        "/d/nowhere", "/d/tosub", "/d/sub/up", "/d/sub/inner", NULL };
         *p; p++)
        CHECK(vfs_unlink(*p) == 0);
    CHECK(vfs_rmdir("/d/sub") == 0 && vfs_rmdir("/d") == 0);
}

static void test_rename(void)
{
    struct pimix_stat st;

    CHECK(vfs_mkdir("/r", 0755) == 0 && vfs_mkdir("/r/a", 0755) == 0 && vfs_mkdir("/r/b", 0755) == 0);
    CHECK(put("/r/a/one", "1") == 0 && put("/r/a/two", "2") == 0);

    CHECK(vfs_rename("/r/a/one", "/r/a/uno") == 0);
    CHECK(same(names("/r/a", 256), "two uno"));
    CHECK(vfs_rename("/r/a/uno", "/r/b/one") == 0);
    CHECK(same(get("/r/b/one"), "1"));
    CHECK(vfs_rename("/r/a/missing", "/r/b/x") == -ENOENT);
    CHECK(vfs_rename("/r/a/two", "/r/nodir/x") == -ENOENT);
    // onto itself changes nothing
    CHECK(vfs_rename("/r/a/two", "/r/a/two") == 0 && same(get("/r/a/two"), "2"));
    // an existing file gives way
    CHECK(vfs_rename("/r/a/two", "/r/b/one") == 0);
    CHECK(same(get("/r/b/one"), "2") && vfs_stat("/r/a/two", 1, &st) == -ENOENT);

    CHECK(vfs_rename("/r/b/one", "/r/a") == -EISDIR);
    CHECK(vfs_rename("/r/a", "/r/b/one") == -ENOTDIR);
    CHECK(vfs_rename("/r/a", "/r/b") == -ENOTEMPTY);
    CHECK(vfs_rename("/r/b", "/r/b/inside") == -EINVAL);
    CHECK(vfs_rename("/r", "/r/b/inside") == -EINVAL);
    CHECK(vfs_rename("/r/a/.", "/r/c") == -EINVAL);
    CHECK(vfs_rename("/r/b", "/dev/b") == -EXDEV);
    CHECK(vfs_rename("/dev", "/r/dev") == -EBUSY);
    CHECK(vfs_rename("/r/a", "/dev") == -EBUSY);

    // a directory moves with what is in it, and both parents' link counts follow
    CHECK(vfs_stat("/r", 1, &st) == 0 && st.nlink == 4);
    CHECK(vfs_rename("/r/b", "/r/a/b") == 0);
    CHECK(same(get("/r/a/b/one"), "2"));
    CHECK(vfs_stat("/r", 1, &st) == 0 && st.nlink == 3);
    CHECK(vfs_stat("/r/a", 1, &st) == 0 && st.nlink == 3);
    CHECK(vfs_stat("/r/a/b/..", 1, &st) == 0 && st.nlink == 3);
    // an empty directory gives way to another
    CHECK(vfs_mkdir("/r/empty", 0755) == 0);
    CHECK(vfs_rename("/r/a", "/r/empty") == 0);
    CHECK(same(names("/r", 256), "empty") && same(get("/r/empty/b/one"), "2"));

    CHECK(vfs_unlink("/r/empty/b/one") == 0 && vfs_rmdir("/r/empty/b") == 0);
    CHECK(vfs_rmdir("/r/empty") == 0 && vfs_rmdir("/r") == 0);
}

static void test_reading_directories(void)
{
    char path[32], expected[256] = "";

    CHECK(vfs_mkdir("/l", 0755) == 0);
    for (int i = 0; i < 20; i++) {
        snprintf(path, sizeof path, "/l/entry%02d", i);
        CHECK(put(path, "") == 0);
        snprintf(expected + strlen(expected), sizeof expected - strlen(expected), "%sentry%02d", i ? " " : "", i);
    }
    // a buffer with room for one entry at a time gives the same list as a large one
    CHECK(same(names("/l", 4096), expected));
    CHECK(same(names("/l", 20), expected));

    // entries removed while the directory is being read are not seen twice, nor are others lost
    char buf[64], seen[21] = "....................";
    int fd = vfs_open("/l", PIMIX_O_RDONLY, 0);
    CHECK(vfs_getdents(fd, buf, 8) == -EINVAL);
    CHECK(vfs_read(fd, buf, sizeof buf) == -EISDIR);
    for (int round = 0;; round++) {
        long got = vfs_getdents(fd, buf, sizeof buf);

        if (got <= 0)
            break;
        for (long at = 0; at < got;) {
            struct pimix_dirent *d = (struct pimix_dirent *)(buf + at);
            int n;

            if (sscanf(d->name, "entry%d", &n) == 1) {
                CHECK(seen[n] == '.' && d->type == PIMIX_DT_REG);
                seen[n] = 'x';
            } else {
                CHECK(d->type == PIMIX_DT_DIR);
            }
            at += d->reclen;
        }
        // remove one that has been returned and one that has not
        snprintf(path, sizeof path, "/l/entry%02d", round);
        vfs_unlink(path);
        snprintf(path, sizeof path, "/l/entry%02d", 19 - round);
        vfs_unlink(path);
    }
    int count = 0;
    for (int i = 0; i < 20; i++)
        count += seen[i] == 'x';
    CHECK(count >= 10 && count < 20);
    // reading on from the end after rewinding starts again
    int64_t off = 0;
    CHECK(vfs_lseek(fd, &off, 0) == 0 && vfs_getdents(fd, buf, sizeof buf) > 0);
    vfs_close(fd);

    for (int i = 0; i < 20; i++) {
        snprintf(path, sizeof path, "/l/entry%02d", i);
        vfs_unlink(path);
    }
    CHECK(same(names("/l", 256), ""));
    CHECK(vfs_getdents(99, buf, sizeof buf) == -EBADF);
    CHECK(vfs_rmdir("/l") == 0);
}

static void test_working_directory(void)
{
    struct pimix_stat st;
    char small[4];

    CHECK(same(cwd(), "/"));
    CHECK(vfs_mkdir("/w", 0755) == 0 && vfs_mkdir("/w/x", 0755) == 0 && vfs_mkdir("/w/x/y", 0755) == 0);
    CHECK(vfs_chdir("/w/x") == 0 && same(cwd(), "/w/x"));
    CHECK(put("here", "relative") == 0 && same(get("/w/x/here"), "relative"));
    CHECK(same(get("./here"), "relative") && same(get("y/../here"), "relative"));
    CHECK(vfs_chdir("y") == 0 && same(cwd(), "/w/x/y"));
    CHECK(vfs_chdir("..") == 0 && same(cwd(), "/w/x"));
    CHECK(vfs_chdir("../..") == 0 && same(cwd(), "/"));
    CHECK(vfs_chdir("/w/x/here") == -ENOTDIR && vfs_chdir("/nowhere") == -ENOENT);

    CHECK(vfs_chdir("/w/x/y") == 0);
    CHECK(vfs_getcwd(small, sizeof small) == -ERANGE);
    CHECK(vfs_getcwd(small, 0) == -ERANGE);
    char exact[7];
    CHECK(vfs_getcwd(exact, 7) == 7 && strcmp(exact, "/w/x/y") == 0);

    // a directory that is removed while a process is in it has no name and takes no new files
    CHECK(vfs_rmdir("/w/x/y") == 0);
    CHECK(vfs_getcwd(exact, 7) == -ENOENT);
    CHECK(put("file", "x") == -ENOENT);
    CHECK(vfs_mkdir("d", 0755) == -ENOENT);
    CHECK(vfs_stat(".", 1, &st) == 0 && st.nlink == 0);
    CHECK(vfs_chdir("..") == -ENOENT);
    CHECK(vfs_chdir("/") == 0);

    int fd = vfs_open("/w/x", PIMIX_O_RDONLY, 0);
    CHECK(vfs_fchdir(fd) == 0 && same(cwd(), "/w/x"));
    vfs_close(fd);
    fd = vfs_open("/w/x/here", PIMIX_O_RDONLY, 0);
    CHECK(vfs_fchdir(fd) == -ENOTDIR && vfs_fchdir(77) == -EBADF);
    vfs_close(fd);

    // across a mount point in both directions
    CHECK(vfs_chdir("/dev") == 0 && same(cwd(), "/dev"));
    CHECK(vfs_stat("null", 1, &st) == 0 && S_ISCHR(st.mode));
    CHECK(vfs_chdir("..") == 0 && same(cwd(), "/"));
    CHECK(vfs_stat("/dev/../w/x/here", 1, &st) == 0 && st.size == 8);
    CHECK(vfs_chdir("/") == 0);
    CHECK(vfs_unlink("/w/x/here") == 0 && vfs_rmdir("/w/x") == 0 && vfs_rmdir("/w") == 0);
}

static void test_devices(void)
{
    struct pimix_stat root, dev, null;
    char buf[32];
    int64_t off = 0;

    CHECK(same(names("/dev", 256), "kmsg log null zero"));
    CHECK(vfs_stat("/", 1, &root) == 0 && vfs_stat("/dev", 1, &dev) == 0 && vfs_stat("/dev/null", 1, &null) == 0);
    CHECK(root.dev != dev.dev && dev.dev == null.dev);
    CHECK(null.mode == (S_IFCHR | 0666) && null.rdev != 0);
    CHECK(vfs_rmdir("/dev") == -EBUSY);
    CHECK(vfs_mkdir("/dev", 0755) == -EEXIST);
    // the directory in the root still lists what is mounted on it, as a directory
    CHECK(same(names("/", 256), "dev"));

    int fd = vfs_open("/dev/null", PIMIX_O_RDWR, 0);
    CHECK(vfs_write(fd, "gone", 4) == 4 && vfs_read(fd, buf, sizeof buf) == 0);
    CHECK(vfs_lseek(fd, &off, 0) == -ESPIPE && vfs_pread(fd, buf, 1, 0) == -ESPIPE);
    CHECK(vfs_getdents(fd, buf, sizeof buf) == -ENOTDIR);
    CHECK(vfs_ioctl(fd, 1, NULL) == -ENOTTY);
    vfs_close(fd);

    fd = vfs_open("/dev/zero", PIMIX_O_RDONLY, 0);
    memset(buf, 'x', sizeof buf);
    CHECK(vfs_read(fd, buf, sizeof buf) == sizeof buf && buf[0] == 0 && buf[31] == 0);
    vfs_close(fd);

    logged[0] = 0;
    fd = vfs_open("/dev/kmsg", PIMIX_O_RDWR, 0);
    CHECK(vfs_write(fd, "to the log\n", 11) == 11 && strcmp(logged, "to the log\n") == 0);
    CHECK(vfs_read(fd, buf, 6) == 6 && memcmp(buf, "to the", 6) == 0);
    CHECK(vfs_read(fd, buf, sizeof buf) == 5 && vfs_read(fd, buf, sizeof buf) == 0);
    vfs_close(fd);

    // a device node whose number no driver has is there but cannot be opened
    CHECK(vfs_mknod("/dev/ghost", S_IFCHR | 0600, 31) == 0);
    CHECK(vfs_open("/dev/ghost", PIMIX_O_RDONLY, 0) == -ENXIO);
    CHECK(vfs_unlink("/dev/ghost") == 0);
    CHECK(vfs_mknod("/fifo", S_IFIFO | 0600, 0) == 0);
    CHECK(vfs_open("/fifo", PIMIX_O_RDONLY, 0) == -ENXIO);
    CHECK(vfs_unlink("/fifo") == 0);
    CHECK(vfs_mknod("/dev/null", S_IFCHR | 0600, 1) == -EEXIST);
}

static void test_log(void)
{
    char buf[LOG_LINE_MAX + 1], big[600];
    int out = vfs_open("/dev/log", PIMIX_O_WRONLY, 0);
    int in = vfs_open("/dev/log", PIMIX_O_RDWR | PIMIX_O_NONBLOCK, 0);
    long n;

    // messages wait for a reader, and there is one reader at a time
    CHECK(out >= 0 && in >= 0 && vfs_open("/dev/log", PIMIX_O_RDONLY, 0) == -EBUSY);
    CHECK(vfs_read(in, buf, sizeof buf) == -EAGAIN);
    CHECK(vfs_write(out, "<38>one", 7) == 7);
    current_cred.euid = 1000;
    CHECK(vfs_write(out, "two", 3) == 3);
    current_cred.euid = 0;
    CHECK(vfs_read(in, buf, sizeof buf) == 9 && !memcmp(buf, "0 <38>one", 9));
    // what the reader has no room for goes with the message
    CHECK(vfs_read(in, buf, 6) == 6 && !memcmp(buf, "1000 t", 6) && vfs_read(in, buf, sizeof buf) == -EAGAIN);

    // the end of a long one is cut off
    memset(big, 'x', sizeof big);
    CHECK(vfs_write(out, big, sizeof big) == sizeof big);
    n = vfs_read(in, buf, sizeof buf);
    CHECK(n > 200 && n <= LOG_LINE_MAX && buf[n - 1] == 'x');

    // round the end of the queue many times
    for (int i = 0; i < 100; i++) {
        CHECK(vfs_write(out, big, 100) == 100 && vfs_write(out, "end", 3) == 3);
        CHECK(vfs_read(in, buf, sizeof buf) == 102 && vfs_read(in, buf, sizeof buf) == 5 && !memcmp(buf, "0 end", 5));
    }

    // those there is no room for are counted, after the ones that were kept
    for (int i = 0; i < 20; i++)
        CHECK(vfs_write(out, big, 100) == 100);
    int kept = 0;
    while ((n = vfs_read(in, buf, sizeof buf)) == 102)
        kept++;
    buf[n > 0 ? n : 0] = 0;
    char note[48];
    snprintf(note, sizeof note, "0 <44>%d messages were lost", 20 - kept);
    CHECK(kept > 5 && kept < 20 && !strcmp(buf, note) && vfs_read(in, buf, sizeof buf) == -EAGAIN);

    // another can read once the first has gone, which a writer going does not make so
    vfs_close(out);
    CHECK(vfs_open("/dev/log", PIMIX_O_RDONLY, 0) == -EBUSY);
    vfs_close(in);
    in = vfs_open("/dev/log", PIMIX_O_RDONLY, 0);
    CHECK(in >= 0);
    vfs_close(in);
}

static void test_descriptors(void)
{
    char buf[8];
    int64_t off = 0;

    CHECK(put("/fd", "abcdef") == 0);
    int fd = vfs_open("/fd", PIMIX_O_RDONLY, 0);
    CHECK(fd == 0);
    int copy = vfs_dup(fd, 0, 0);
    CHECK(copy == 1);
    // both descriptors are the same open file, with one position
    CHECK(vfs_read(fd, buf, 2) == 2 && vfs_read(copy, buf, 2) == 2 && memcmp(buf, "cd", 2) == 0);
    CHECK(vfs_dup2(fd, 10) == 10 && vfs_read(10, buf, 1) == 1 && buf[0] == 'e');
    CHECK(vfs_dup2(fd, fd) == fd);
    CHECK(vfs_dup2(fd, FD_MAX) == -EBADF && vfs_dup2(fd, -1) == -EBADF && vfs_dup2(20, 3) == -EBADF);
    CHECK(vfs_dup(20, 0, 0) == -EBADF);
    // a second open of the same file has a position of its own
    int second = vfs_open("/fd", PIMIX_O_RDONLY, 0);
    CHECK(second == 2 && vfs_read(second, buf, 1) == 1 && buf[0] == 'a');
    // dup2 onto an open descriptor closes what was there
    CHECK(vfs_dup2(second, 10) == 10 && vfs_read(10, buf, 1) == 1 && buf[0] == 'b');

    CHECK(vfs_fcntl(fd, PIMIX_F_DUPFD, 5) == 5);
    CHECK(vfs_fcntl(fd, PIMIX_F_DUPFD_CLOEXEC, 5) == 6);
    CHECK(vfs_fcntl(5, PIMIX_F_GETFD, 0) == 0 && vfs_fcntl(6, PIMIX_F_GETFD, 0) == PIMIX_FD_CLOEXEC);
    CHECK(vfs_fcntl(5, PIMIX_F_SETFD, PIMIX_FD_CLOEXEC) == 0 && vfs_fcntl(5, PIMIX_F_GETFD, 0) == PIMIX_FD_CLOEXEC);
    CHECK(vfs_fcntl(fd, PIMIX_F_DUPFD, FD_MAX) == -EINVAL);
    CHECK(vfs_fcntl(fd, PIMIX_F_GETFL, 0) == PIMIX_O_RDONLY);
    CHECK(vfs_fcntl(fd, PIMIX_F_SETFL, PIMIX_O_NONBLOCK | PIMIX_O_WRONLY) == 0);
    CHECK(vfs_fcntl(fd, PIMIX_F_GETFL, 0) == (PIMIX_O_RDONLY | PIMIX_O_NONBLOCK));
    CHECK(vfs_fcntl(fd, 999, 0) == -EINVAL && vfs_fcntl(30, PIMIX_F_GETFD, 0) == -EBADF);
    // the flag belongs to the descriptor and is not passed on by dup2
    CHECK(vfs_dup2(6, 7) == 7 && vfs_fcntl(7, PIMIX_F_GETFD, 0) == 0);

    // a process that inherits these gets all of them, and loses the marked ones when it runs
    // a new program
    struct fs_context child;
    fs_context_copy(&child, &context);
    current_context = &child;
    CHECK(vfs_lseek(5, &off, 1) == 0 && off == 5);
    fs_context_exec(&child);
    CHECK(fd_file(5) == NULL && fd_file(6) == NULL && fd_file(7) != NULL && fd_file(0) != NULL);
    CHECK(vfs_read(0, buf, 1) == 1 && buf[0] == 'f');
    fs_context_release(&child);
    current_context = &context;
    // and the position moved for the parent as well
    CHECK(vfs_read(fd, buf, 1) == 0);

    for (int i = 0; i < FD_MAX; i++)
        vfs_close(i);
    for (int i = 0; i < FD_MAX; i++)
        CHECK(vfs_open("/fd", PIMIX_O_RDONLY, 0) == i);
    CHECK(vfs_open("/fd", PIMIX_O_RDONLY, 0) == -EMFILE);
    CHECK(vfs_dup(0, 0, 0) == -EMFILE);
    int ends[2];
    CHECK(vfs_pipe(ends) == -EMFILE);
    vfs_close(3);
    CHECK(vfs_pipe(ends) == -EMFILE && fd_file(3) == NULL);
    for (int i = 0; i < FD_MAX; i++)
        vfs_close(i);
    CHECK(vfs_unlink("/fd") == 0);
}

static void test_pipes(void)
{
    struct pimix_stat st;
    uint8_t out[6000], in[6000];
    int fds[2];
    int64_t off = 0;

    for (size_t i = 0; i < sizeof out; i++)
        out[i] = (uint8_t)(i * 13 + i / 7);

    CHECK(vfs_pipe(fds) == 0 && fds[0] == 0 && fds[1] == 1);
    CHECK(vfs_fstat(fds[0], &st) == 0 && S_ISFIFO(st.mode));
    CHECK(vfs_lseek(fds[0], &off, 0) == -ESPIPE);
    CHECK(vfs_write(fds[0], out, 1) == -EBADF && vfs_read(fds[1], in, 1) == -EBADF);
    CHECK(vfs_ftruncate(fds[1], 0) == -EINVAL);

    // what is written comes out in order, across the point where the buffer wraps round
    size_t sent = 0, received = 0;
    for (int round = 0; round < 40; round++) {
        size_t n = 100 + (size_t)round * 37 % (BOARD_PIPE * 2 / 9);

        if (sent + n > sizeof out)
            break;
        CHECK(vfs_write(fds[1], out + sent, n) == (long)n);
        sent += n;
        long got = vfs_read(fds[0], in + received, n / 2 + 1);
        CHECK(got == (long)(n / 2 + 1));
        received += (size_t)got;
        if (sent - received > BOARD_PIPE * 2 / 3) {
            got = vfs_read(fds[0], in + received, sizeof in - received);
            CHECK(got == (long)(sent - received));
            received += (size_t)got;
        }
    }
    long rest = sent == received ? 0 : vfs_read(fds[0], in + received, sizeof in - received);
    CHECK(rest == (long)(sent - received));
    CHECK(memcmp(in, out, sent) == 0);

    // without waiting: an empty pipe has nothing to read, a full one takes no more
    CHECK(vfs_fcntl(fds[0], PIMIX_F_SETFL, PIMIX_O_NONBLOCK) == 0);
    CHECK(vfs_fcntl(fds[1], PIMIX_F_SETFL, PIMIX_O_NONBLOCK) == 0);
    CHECK(vfs_read(fds[0], in, 10) == -EAGAIN);
    CHECK(vfs_read(fds[0], in, 0) == 0);
    CHECK(vfs_write(fds[1], out, sizeof out) == BOARD_PIPE);
    CHECK(vfs_write(fds[1], out, 1) == -EAGAIN);
    CHECK(vfs_read(fds[0], in, 100) == 100);
    // a small write goes in whole or not at all
    CHECK(vfs_write(fds[1], out, 200) == -EAGAIN);
    CHECK(vfs_write(fds[1], out, 100) == 100);
    CHECK(vfs_read(fds[0], in, sizeof in) == BOARD_PIPE && memcmp(in, out + 100, BOARD_PIPE - 100) == 0);

    // when the writing end is closed, what was written can still be read, and then the file ends
    int writer2 = vfs_dup(fds[1], 0, 0);
    CHECK(vfs_write(fds[1], "last", 4) == 4);
    vfs_close(fds[1]);
    CHECK(vfs_read(fds[0], in, 2) == 2);
    CHECK(vfs_read(fds[0], in, 10) == 2 && vfs_read(fds[0], in, 10) == -EAGAIN);
    vfs_close(writer2);
    CHECK(vfs_read(fds[0], in, 10) == 0);
    vfs_close(fds[0]);

    // when the reading end is closed, writing fails
    CHECK(vfs_pipe(fds) == 0);
    CHECK(vfs_write(fds[1], "x", 1) == 1);
    vfs_close(fds[0]);
    CHECK(vfs_write(fds[1], "x", 1) == -EPIPE);
    vfs_close(fds[1]);
}

static void test_boot_archive(const char *file)
{
    struct pimix_stat st;
    struct vnode *v;
    size_t size, mapped;
    FILE *f = fopen(file, "rb");

    CHECK(f != NULL);
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    size = (size_t)ftell(f);
    rewind(f);
    uint8_t *archive = aligned_alloc(16, (size + 15) & ~(size_t)15), *pristine = malloc(size);
    CHECK(fread(archive, 1, size, f) == size);
    fclose(f);
    memcpy(pristine, archive, size);

    CHECK(vfs_mkdir("/etc", 0700) == 0);
    CHECK(bootfs_unpack(archive, size) == 0);
    CHECK(same(names("/", 256), "bin dev etc readme tmp var"));
    CHECK(same(names("/var", 256), "empty") && same(names("/var/empty", 256), ""));
    CHECK(same(names("/bin", 256), "added tool"));
    CHECK(same(names("/etc", 256), "motd rc"));
    CHECK(same(get("/readme"), "about this system\n"));
    CHECK(same(get("/etc/motd"), "welcome\n"));
    CHECK(same(get("/etc/rc"), "welcome\n"));
    CHECK(same(get("/bin/added"), "an added file\n"));
    // a directory that was there already takes the mode the archive gives it, and the mask
    // for new files takes nothing away from any of them
    CHECK(mode_of("/etc") == (S_IFDIR | 0755));
    CHECK(mode_of("/tmp") == (S_IFDIR | 01777) && mode_of("/var/empty") == (S_IFDIR | 0755));
    CHECK(mode_of("/bin/tool") == (S_IFREG | 0755) && mode_of("/readme") == (S_IFREG | 0644));
    CHECK(vfs_stat("/etc/rc", 0, &st) == 0 && S_ISLNK(st.mode));
    CHECK(vfs_stat("/readme", 0, &st) == 0 && st.mtime.sec == 1234567890 && st.uid == 0);

    // the contents are used where they lie in the archive, at a multiple of 16
    CHECK(vfs_lookup("/bin/tool", 1, &v) == 0);
    const uint8_t *text = v->ops->map(v, &mapped);
    CHECK(text >= archive && text < archive + size && ((uintptr_t)text & 15) == 0 && mapped == 10);
    CHECK(text && memcmp(text, "#!/bin/sh\n", 10) == 0);

    // until the file is written to, when they are copied and the archive stays as it was
    size_t free_before = pmem_free_pages();
    int fd = vfs_open("/bin/tool", PIMIX_O_WRONLY, 0);
    CHECK(vfs_pwrite(fd, "?", 1, 1) == 1);
    vfs_close(fd);
    CHECK(same(get("/bin/tool"), "#?/bin/sh\n"));
    CHECK(v->ops->map(v, &mapped) == NULL);
    CHECK(pmem_free_pages() == free_before - 1);
    vnode_put(v);
    CHECK(vfs_truncate("/readme", 5) == 0 && same(get("/readme"), "about"));
    CHECK(put("/etc/motd", "new") == 0 && same(get("/etc/motd"), "new"));
    CHECK(memcmp(archive, pristine, size) == 0);

    // an archive that has been cut short or damaged is refused, not read beyond its end
    CHECK(bootfs_unpack(archive, 15) == -EINVAL);
    CHECK(bootfs_unpack(archive, size - 1) == -EINVAL);
    archive[0] ^= 1;
    CHECK(bootfs_unpack(archive, size) == -EINVAL);
    archive[0] ^= 1;
    uint32_t wild = 0xfffffff0;
    memcpy(archive + 16 + 16, &wild, 4);
    CHECK(bootfs_unpack(archive, size) == -EINVAL);

    for (const char *const *p = (const char *const[]){ "/readme", "/etc/motd", "/etc/rc", "/bin/tool", "/bin/added", NULL };
         *p; p++)
        CHECK(vfs_unlink(*p) == 0);
    CHECK(vfs_rmdir("/etc") == 0 && vfs_rmdir("/bin") == 0 && vfs_rmdir("/tmp") == 0);
    CHECK(vfs_rmdir("/var/empty") == 0 && vfs_rmdir("/var") == 0);
    free(archive);
    free(pristine);
}

// Runs a mix of operations with the nth allocation failing, for every n until the whole mix
// succeeds; whatever fails must fail cleanly and leave nothing behind.
// Paths looked up from a directory that is open.
static void test_directory_descriptors(void)
{
    struct pimix_timespec times[2] = { { 500, PIMIX_UTIME_OMIT, 0 }, { 600, 0, 0 } };
    struct pimix_stat st, st2;
    char buf[32];

    CHECK(vfs_mkdir("/at", 0755) == 0 && vfs_mkdir("/at/inner", 0755) == 0 && put("/at/file", "abc") == 0);
    int dir = vfs_open("/at", PIMIX_O_RDONLY, 0), inner = vfs_open("/at/inner", PIMIX_O_RDONLY, 0);
    int file = vfs_open("/at/file", PIMIX_O_RDONLY, 0);
    CHECK(dir >= 0 && inner >= 0 && file >= 0);

    CHECK(vfs_statat(dir, "file", 0, &st) == 0 && st.size == 3);
    CHECK(vfs_statat(inner, "../file", 0, &st2) == 0 && st2.ino == st.ino);
    CHECK(vfs_statat(inner, "/at/file", 0, &st2) == 0 && st2.ino == st.ino);
    CHECK(vfs_statat(77, "/at/file", 0, &st2) == 0 && vfs_statat(77, "file", 0, &st2) == -EBADF);
    CHECK(vfs_statat(file, "file", 0, &st2) == -ENOTDIR && vfs_statat(dir, "", 0, &st2) == -ENOENT);
    // with an empty path and the flag for it, the open file itself, whatever kind it is
    CHECK(vfs_statat(file, "", PIMIX_AT_EMPTY_PATH, &st2) == 0 && st2.ino == st.ino);
    CHECK(vfs_statat(dir, "", PIMIX_AT_EMPTY_PATH, &st2) == 0 && S_ISDIR(st2.mode));
    CHECK(vfs_statat(77, "", PIMIX_AT_EMPTY_PATH, &st2) == -EBADF);
    CHECK(vfs_chmodat(file, "", 0600, PIMIX_AT_EMPTY_PATH) == 0 && mode_of("/at/file") == (S_IFREG | 0600));
    CHECK(vfs_chownat(dir, "file", 3, UINT32_MAX, 0) == 0 && vfs_statat(dir, "file", 0, &st) == 0 && st.uid == 3);

    CHECK(vfs_utimensat(file, "", times, PIMIX_AT_EMPTY_PATH) == 0 && vfs_statat(dir, "file", 0, &st2) == 0);
    CHECK(st2.atime.sec == st.atime.sec && st2.mtime.sec == 600);
    times[0].nsec = 0;
    times[1].nsec = PIMIX_UTIME_OMIT;
    CHECK(vfs_utimensat(dir, "file", times, 0) == 0 && vfs_statat(dir, "file", 0, &st2) == 0);
    CHECK(st2.atime.sec == 500 && st2.mtime.sec == 600);

    int made = vfs_openat(inner, "new", PIMIX_O_WRONLY | PIMIX_O_CREAT, 0644);
    CHECK(made >= 0 && vfs_close(made) == 0 && same(names("/at/inner", 64), "new"));
    CHECK(vfs_symlinkat("../file", inner, "link") == 0 && vfs_readlinkat(inner, "link", buf, sizeof buf) == 7);
    CHECK(vfs_statat(inner, "link", PIMIX_AT_SYMLINK_NOFOLLOW, &st2) == 0 && S_ISLNK(st2.mode));
    CHECK(vfs_statat(inner, "link", 0, &st2) == 0 && st2.ino == st.ino);
    CHECK(vfs_linkat(inner, "link", dir, "hard", PIMIX_AT_SYMLINK_FOLLOW) == 0 && mode_of("/at/hard") == (S_IFREG | 0600));
    CHECK(vfs_linkat(inner, "link", dir, "soft", 0) == 0 && vfs_readlinkat(dir, "soft", buf, sizeof buf) == 7);
    CHECK(vfs_renameat(dir, "hard", inner, "moved") == 0 && same(names("/at/inner", 64), "link moved new"));
    CHECK(vfs_mkdirat(inner, "deeper", 0755) == 0 && vfs_mknodat(inner, "fifo", S_IFIFO | 0600, 0) == 0);
    CHECK(vfs_accessat(inner, "deeper", 1, 0) == 0 && vfs_accessat(inner, "none", 0, 0) == -ENOENT);
    CHECK(vfs_unlinkat(inner, "deeper", 0) == -EISDIR && vfs_unlinkat(inner, "moved", PIMIX_AT_REMOVEDIR) == -ENOTDIR);
    CHECK(vfs_unlinkat(inner, "deeper", PIMIX_AT_REMOVEDIR) == 0 && vfs_unlinkat(inner, "fifo", 0) == 0);
    CHECK(vfs_unlinkat(inner, "moved", 0) == 0 && vfs_unlinkat(inner, "link", 0) == 0 && vfs_unlinkat(inner, "new", 0) == 0);

    // a directory that has been removed stays open, with nothing in it and nowhere to go
    CHECK(vfs_rmdir("/at/inner") == 0 && vfs_statat(inner, "x", 0, &st2) == -ENOENT);
    CHECK(vfs_openat(inner, "x", PIMIX_O_WRONLY | PIMIX_O_CREAT, 0644) == -ENOENT);

    CHECK(vfs_close(file) == 0 && vfs_close(inner) == 0 && vfs_close(dir) == 0);
    CHECK(vfs_unlink("/at/soft") == 0 && vfs_unlink("/at/file") == 0 && vfs_rmdir("/at") == 0);
}

struct mount_list {
    char text[256];
};

static void list_mount(const struct mount *m, void *arg)
{
    struct mount_list *l = arg;

    snprintf(l->text + strlen(l->text), sizeof l->text - strlen(l->text), "%s %s %s%s;", m->source, m->target,
             m->type, (m->flags & PIMIX_MS_RDONLY) ? " ro" : "");
}

static void test_mounting(void)
{
    struct pimix_stat root_st, st;
    struct pimix_statfs fs;
    struct mount_list list = { "" };
    int fd, dir;

    CHECK(vfs_mkdir("/mnt", 0755) == 0 && vfs_mkdir("/mnt/a", 0755) == 0 && put("/mnt/a/under", "hidden") == 0);
    CHECK(vfs_mount_at("none", "/mnt/a", "nosuch", 0, NULL) == -ENODEV);
    CHECK(vfs_mount_at("none", "/mnt/a/under", "tmpfs", 0, NULL) == -ENOTDIR);
    CHECK(vfs_mount_at("none", "/mnt/b", "tmpfs", 0, NULL) == -ENOENT);
    // without a kind, a device is looked for, and a device is what the source must be
    CHECK(vfs_mount_at("/mnt/a/under", "/mnt/a", NULL, 0, NULL) == -ENOTBLK);
    CHECK(vfs_mount_at("/dev/null", "/mnt/a", "auto", 0, NULL) == -ENOTBLK);
    CHECK(vfs_umount("/mnt/a") == -EINVAL && vfs_umount("/") == -EINVAL && vfs_umount("/nowhere") == -ENOENT);

    long blocks_before = blocks_live;
    CHECK(vfs_mount_at("none", "/mnt/a", "tmpfs", 0, NULL) == 0);
    CHECK(vfs_stat("/mnt/a/under", 1, &st) == -ENOENT);
    CHECK(put("/mnt/a/f", "on the new one") == 0 && vfs_mkdir("/mnt/a/d", 0755) == 0);
    CHECK(vfs_stat("/", 1, &root_st) == 0 && vfs_stat("/mnt/a/f", 1, &st) == 0 && st.dev != root_st.dev);
    CHECK(vfs_statfs("/mnt/a/d", &fs) == 0 && same(fs.type, "tmpfs") && fs.bsize == 4096 && fs.blocks == pmem_total_pages());
    CHECK(fs.bfree == pmem_free_pages() && fs.flags == 0);
    vfs_each_mount(list_mount, &list);
    CHECK(same(list.text, "none / tmpfs;none /dev tmpfs;none /mnt/a tmpfs;"));
    CHECK(vfs_rmdir("/mnt/a") == -EBUSY && vfs_rename("/mnt/a", "/mnt/b") == -EBUSY);
    CHECK(vfs_rename("/mnt/a/f", "/mnt/f") == -EXDEV && vfs_link("/mnt/a/f", "/mnt/f") == -EXDEV);
    CHECK(vfs_sync() == 0);

    // in use by a current directory, by an open file, and by a file system mounted within it
    CHECK(vfs_chdir("/mnt/a/d") == 0 && same(cwd(), "/mnt/a/d") && vfs_umount("/mnt/a") == -EBUSY);
    CHECK(vfs_chdir("../..") == 0 && same(cwd(), "/mnt") && vfs_chdir("/") == 0);
    fd = vfs_open("/mnt/a/f", PIMIX_O_RDONLY, 0);
    CHECK(fd >= 0 && vfs_umount("/mnt/a") == -EBUSY && vfs_fsync(fd) == 0 && vfs_close(fd) == 0);
    CHECK(vfs_mount_at("none", "/mnt/a/d", "tmpfs", 0, NULL) == 0 && put("/mnt/a/d/inner", "x") == 0);
    CHECK(vfs_umount("/mnt/a") == -EBUSY);
    CHECK(vfs_umount("/mnt/a/d") == 0 && vfs_stat("/mnt/a/d/inner", 1, &st) == -ENOENT);

    // a second one on the same place hides the first until it is taken off again
    CHECK(vfs_mount_at("none", "/mnt/a", "tmpfs", 0, NULL) == 0);
    CHECK(vfs_stat("/mnt/a/f", 1, &st) == -ENOENT && put("/mnt/a/top", "t") == 0);
    CHECK(vfs_umount("/mnt/a") == 0 && same(get("/mnt/a/f"), "on the new one"));
    CHECK(vfs_stat("/mnt/a/top", 1, &st) == -ENOENT);

    // one that cannot be written, which mount can change
    CHECK(vfs_mount_at("none", "/mnt/a", NULL, PIMIX_MS_REMOUNT | PIMIX_MS_RDONLY, NULL) == 0);
    CHECK(vfs_statfs("/mnt/a", &fs) == 0 && fs.flags == PIMIX_MS_RDONLY);
    CHECK(put("/mnt/a/g", "x") == -EROFS && put("/mnt/a/f", "x") == -EROFS && same(get("/mnt/a/f"), "on the new one"));
    CHECK(vfs_mkdir("/mnt/a/e", 0755) == -EROFS && vfs_unlink("/mnt/a/f") == -EROFS && vfs_rmdir("/mnt/a/d") == -EROFS);
    CHECK(vfs_rename("/mnt/a/f", "/mnt/a/g") == -EROFS && vfs_link("/mnt/a/f", "/mnt/a/g") == -EROFS);
    CHECK(vfs_symlink("f", "/mnt/a/g") == -EROFS && vfs_chmod("/mnt/a/f", 0600) == -EROFS);
    CHECK(vfs_chown("/mnt/a/f", 1, 1) == -EROFS && vfs_utimens("/mnt/a/f", NULL) == -EROFS);
    CHECK(vfs_truncate("/mnt/a/f", 0) == -EROFS && vfs_mknod("/mnt/a/n", S_IFIFO | 0600, 0) == -EROFS);
    CHECK(vfs_mount_at("none", "/mnt/a/d", NULL, PIMIX_MS_REMOUNT, NULL) == -EINVAL);
    CHECK(vfs_mount_at("none", "/mnt/a", NULL, PIMIX_MS_REMOUNT, NULL) == 0);
    fd = vfs_open("/mnt/a/f", PIMIX_O_WRONLY | PIMIX_O_APPEND, 0);
    CHECK(fd >= 0 && vfs_write(fd, ", twice", 7) == 7);
    CHECK(vfs_mount_at("none", "/mnt/a", NULL, PIMIX_MS_REMOUNT | PIMIX_MS_RDONLY, NULL) == 0);
    CHECK(vfs_write(fd, "!", 1) == -EROFS && vfs_ftruncate(fd, 0) == -EROFS && vfs_close(fd) == 0);
    CHECK(same(get("/mnt/a/f"), "on the new one, twice"));
    CHECK(vfs_mount_at("none", "/mnt/a", NULL, PIMIX_MS_REMOUNT, NULL) == 0);

    // a directory mounted a second time at another place: one directory with two names
    CHECK(vfs_mkdir("/bound", 0755) == 0);
    CHECK(vfs_mount_at("/mnt/a/f", "/bound", NULL, PIMIX_MS_BIND, NULL) == -ENOTDIR);
    CHECK(vfs_mount_at("/mnt/a/d", "/bound", NULL, PIMIX_MS_BIND, NULL) == 0);
    CHECK(put("/bound/new", "through the second name") == 0 && same(get("/mnt/a/d/new"), "through the second name"));
    CHECK(vfs_mkdir("/mnt/a/d/deep", 0755) == 0 && vfs_stat("/bound/deep", 1, &st) == 0 && S_ISDIR(st.mode));
    // each name leads back up the way it came
    CHECK(vfs_chdir("/bound/deep") == 0 && same(cwd(), "/bound/deep"));
    CHECK(vfs_chdir("..") == 0 && same(cwd(), "/bound") && vfs_chdir("..") == 0 && same(cwd(), "/"));
    CHECK(vfs_chdir("/mnt/a/d/deep") == 0 && same(cwd(), "/mnt/a/d/deep"));
    CHECK(vfs_chdir("..") == 0 && same(cwd(), "/mnt/a/d") && vfs_chdir("..") == 0 && same(cwd(), "/mnt/a"));
    CHECK(vfs_stat("/bound/../mnt/a/f", 1, &st) == 0 && vfs_stat("/mnt/a/d/../f", 1, &st) == 0);
    CHECK(vfs_stat("/bound/../f", 1, &st) == -ENOENT);
    // and so does a directory that was opened by one of them
    dir = vfs_open("/bound", PIMIX_O_RDONLY | PIMIX_O_DIRECTORY, 0);
    CHECK(dir >= 0 && vfs_chdir("/") == 0 && vfs_fchdir(dir) == 0 && same(cwd(), "/bound"));
    fd = vfs_openat(dir, "../mnt/a/f", PIMIX_O_RDONLY, 0);
    CHECK(fd >= 0 && vfs_close(fd) == 0);
    list.text[0] = 0;
    vfs_each_mount(list_mount, &list);
    CHECK(same(list.text, "none / tmpfs;none /dev tmpfs;none /mnt/a tmpfs;/mnt/a/d /bound tmpfs;"));
    // the file system is in use for as long as a part of it is mounted elsewhere, and that
    // mount for as long as anything is in it
    CHECK(vfs_umount("/mnt/a") == -EBUSY && vfs_umount("/bound") == -EBUSY);
    CHECK(vfs_chdir("/") == 0 && vfs_umount("/bound") == -EBUSY);
    CHECK(vfs_close(dir) == 0 && vfs_umount("/bound") == 0);
    CHECK(vfs_stat("/bound/new", 1, &st) == -ENOENT && same(get("/mnt/a/d/new"), "through the second name"));
    CHECK(vfs_rmdir("/bound") == 0);

    CHECK(vfs_umount("/mnt/a") == 0);
    CHECK(blocks_live == blocks_before);
    CHECK(same(get("/mnt/a/under"), "hidden"));
    CHECK(vfs_unlink("/mnt/a/under") == 0 && vfs_rmdir("/mnt/a") == 0 && vfs_rmdir("/mnt") == 0);
}

static void test_running_out_of_memory(void)
{
    long blocks_before = blocks_live;
    size_t pages_before = pmem_free_pages();
    int completed = 0;

    for (long n = 1; n < 200 && !completed; n++) {
        int fds[2], ok = 1;

        fail_at = n;
        ok &= vfs_mkdir("/m", 0755) == 0;
        ok &= vfs_mkdir("/m/sub", 0755) == 0;
        ok &= put("/m/file", "some contents") == 0;
        ok &= vfs_symlink("file", "/m/link") == 0;
        ok &= vfs_link("/m/file", "/m/hard") == 0;
        ok &= vfs_rename("/m/file", "/m/sub/moved") == 0;
        ok &= strcmp(get("/m/link"), "<error -2>") == 0;
        ok &= strcmp(get("/m/sub/moved"), "some contents") == 0;
        if (vfs_pipe(fds) == 0) {
            vfs_close(fds[0]);
            vfs_close(fds[1]);
        } else {
            ok = 0;
        }
        int dir = vfs_open("/m/sub", PIMIX_O_RDONLY, 0);
        ok &= dir >= 0 && vfs_statat(dir, "moved", 0, &(struct pimix_stat){ 0 }) == 0;
        ok &= dir >= 0 && vfs_symlinkat("moved", dir, "second") == 0;
        vfs_close(dir);
        ok &= vfs_chdir("/m/sub") == 0 && vfs_getcwd((char[32]){ 0 }, 32) > 0;
        completed = ok && fail_at > 0;
        fail_at = 0;

        CHECK(vfs_chdir("/") == 0);
        vfs_unlink("/m/sub/second");
        vfs_unlink("/m/sub/moved");
        vfs_unlink("/m/file");
        vfs_unlink("/m/hard");
        vfs_unlink("/m/link");
        vfs_rmdir("/m/sub");
        vfs_rmdir("/m");
        CHECK(same(names("/", 256), "dev"));
        CHECK(blocks_live == blocks_before && pmem_free_pages() == pages_before);
        for (int fd = 0; fd < FD_MAX; fd++)
            CHECK(fd_file(fd) == NULL);
    }
    CHECK(completed);
}

static void become(uint32_t uid, uint32_t gid)
{
    current_cred = (struct cred){ .uid = uid, .euid = uid, .gid = gid, .egid = gid };
}

static void test_permissions(void)
{
    struct pimix_stat st;
    struct pimix_timespec then[2] = { { .sec = 100 }, { .sec = 100 } };
    int fd;

    CHECK(vfs_mkdir("/home", 0755) == 0 && vfs_mkdir("/home/ann", 0700) == 0 && vfs_mkdir("/shared", 0755) == 0);
    CHECK(vfs_chmod("/shared", 01777) == 0);
    CHECK(vfs_chown("/home/ann", 1000, 1000) == 0);
    CHECK(put("/secret", "root's") == 0 && vfs_chmod("/secret", 0600) == 0);
    CHECK(put("/public", "anyone's") == 0 && vfs_chmod("/public", 0644) == 0);
    CHECK(put("/staff", "the group's") == 0 && vfs_chown("/staff", 0, 50) == 0 && vfs_chmod("/staff", 0660) == 0);

    become(1000, 1000);
    // what the mode says of the owner, the group and everyone else
    CHECK(vfs_open("/secret", PIMIX_O_RDONLY, 0) == -EACCES && vfs_open("/secret", PIMIX_O_WRONLY, 0) == -EACCES);
    CHECK((fd = vfs_open("/public", PIMIX_O_RDONLY, 0)) >= 0 && vfs_close(fd) == 0);
    CHECK(vfs_open("/public", PIMIX_O_WRONLY, 0) == -EACCES && vfs_open("/public", PIMIX_O_RDWR, 0) == -EACCES);
    CHECK(vfs_open("/public", PIMIX_O_RDONLY | PIMIX_O_TRUNC, 0) == -EACCES && vfs_truncate("/public", 0) == -EACCES);
    CHECK(vfs_open("/staff", PIMIX_O_RDWR, 0) == -EACCES);
    CHECK(vfs_access("/public", 4) == 0 && vfs_access("/public", 2) == -EACCES && vfs_access("/secret", 4) == -EACCES);
    CHECK(vfs_stat("/secret", 1, &st) == 0 && st.uid == 0);
    // nothing can be made or removed where the directory does not allow it
    CHECK(vfs_open("/new", PIMIX_O_WRONLY | PIMIX_O_CREAT, 0644) == -EACCES && vfs_mkdir("/dir", 0755) == -EACCES);
    CHECK(vfs_unlink("/public") == -EACCES && vfs_rename("/public", "/mine") == -EACCES);
    CHECK(vfs_symlink("/secret", "/link") == -EACCES && vfs_link("/public", "/hard") == -EACCES);
    // only an owner changes a mode, and nobody but root an owner
    CHECK(vfs_chmod("/public", 0666) == -EPERM && vfs_chown("/public", 1000, 1000) == -EPERM);
    CHECK(vfs_utimens("/public", then) == -EPERM && vfs_utimens("/public", NULL) == -EACCES);
    CHECK(vfs_mknod("/home/ann/null", S_IFCHR | 0666, 0x0103) == -EPERM);
    CHECK(vfs_mount_at(NULL, "/home/ann", "tmpfs", 0, NULL) == -EPERM && vfs_umount("/dev") == -EPERM);

    // what a user makes is the user's, and is closed to others by its mode
    CHECK(put("/home/ann/notes", "ann's") == 0 && vfs_stat("/home/ann/notes", 1, &st) == 0);
    CHECK(st.uid == 1000 && st.gid == 1000);
    CHECK(vfs_mkdir("/home/ann/dir", 0755) == 0 && vfs_stat("/home/ann/dir", 1, &st) == 0 && st.uid == 1000);
    CHECK(vfs_symlink("notes", "/home/ann/link") == 0 && vfs_stat("/home/ann/link", 0, &st) == 0 && st.uid == 1000);
    CHECK(vfs_chmod("/home/ann/notes", 0640) == 0 && vfs_utimens("/home/ann/notes", then) == 0);
    CHECK(vfs_chown("/home/ann/notes", 1000, 50) == -EPERM && vfs_chown("/home/ann/notes", UINT32_MAX, 1000) == 0);
    // a file made with a mode that forbids writing can still be written by the call that made it
    CHECK((fd = vfs_open("/home/ann/fixed", PIMIX_O_WRONLY | PIMIX_O_CREAT, 0444)) >= 0);
    CHECK(vfs_write(fd, "x", 1) == 1 && vfs_close(fd) == 0);
    CHECK(vfs_open("/home/ann/fixed", PIMIX_O_WRONLY, 0) == -EACCES);
    CHECK(put("/shared/anns", "ann's") == 0);

    become(1001, 50);
    // a directory that cannot be searched hides everything below it
    CHECK(vfs_stat("/home/ann/notes", 1, &st) == -EACCES && vfs_chdir("/home/ann") == -EACCES);
    CHECK(vfs_open("/home/ann", PIMIX_O_RDONLY | PIMIX_O_DIRECTORY, 0) == -EACCES);
    CHECK((fd = vfs_open("/staff", PIMIX_O_RDWR, 0)) >= 0 && vfs_close(fd) == 0);
    // in a sticky directory anyone makes files and only their owners remove them
    CHECK(put("/shared/bobs", "bob's") == 0);
    CHECK(vfs_unlink("/shared/anns") == -EPERM && vfs_rename("/shared/anns", "/shared/taken") == -EPERM);
    CHECK(vfs_rename("/shared/bobs", "/shared/anns") == -EPERM);
    CHECK(vfs_unlink("/shared/bobs") == 0);

    // access() asks for the user who started the program, not the one it acts as
    current_cred = (struct cred){ .uid = 1001, .euid = 0, .gid = 50, .egid = 0 };
    CHECK(vfs_access("/secret", 4) == -EACCES && vfs_accessat(PIMIX_AT_FDCWD, "/secret", 4, PIMIX_AT_EACCESS) == 0);
    CHECK((fd = vfs_open("/secret", PIMIX_O_RDONLY, 0)) >= 0 && vfs_close(fd) == 0);

    become(0, 0);
    // root is stopped by no mode, except that a file nobody may run is not run
    CHECK((fd = vfs_open("/home/ann/fixed", PIMIX_O_WRONLY, 0)) >= 0 && vfs_close(fd) == 0);
    CHECK(vfs_access("/secret", 6) == 0 && vfs_access("/secret", 1) == -EACCES);
    CHECK(vfs_chown("/home/ann/notes", 1001, 50) == 0);
    CHECK(vfs_unlink("/home/ann/notes") == 0 && vfs_unlink("/home/ann/fixed") == 0 && vfs_unlink("/home/ann/link") == 0);
    CHECK(vfs_rmdir("/home/ann/dir") == 0 && vfs_rmdir("/home/ann") == 0 && vfs_rmdir("/home") == 0);
    CHECK(vfs_unlink("/shared/anns") == 0 && vfs_rmdir("/shared") == 0);
    CHECK(vfs_unlink("/secret") == 0 && vfs_unlink("/public") == 0 && vfs_unlink("/staff") == 0);
}

int main(int argc, char **argv)
{
    void *memory = aligned_alloc(PMEM_PAGE_SIZE, PAGES * PMEM_PAGE_SIZE);

    pmem_init((uintptr_t)memory, PAGES * PMEM_PAGE_SIZE);
    vfs_init();
    CHECK(vfs_mkdir("/x", 0755) == -ENOENT);
    struct mount *root = tmpfs_create();
    CHECK(vfs_mount(root, "/dev") == -ENOENT);
    CHECK(vfs_mount(root, "/") == 0);
    CHECK(dev_init() == 0 && logdev_init() == 0);
    CHECK(vfs_register_fs(&tmpfs_type) == 0);

    long blocks_before = blocks_live;
    size_t pages_before = pmem_free_pages();

    test_directories();
    test_files();
    test_links();
    test_rename();
    test_reading_directories();
    test_working_directory();
    test_devices();
    test_log();
    test_descriptors();
    test_pipes();
    test_directory_descriptors();
    test_mounting();
    test_permissions();
    if (argc > 1)
        test_boot_archive(argv[1]);
    else
        CHECK(!"no boot archive given");
    test_running_out_of_memory();

    // every test removed what it made, so nothing may be left allocated
    CHECK(same(names("/", 256), "dev"));
    CHECK(blocks_live == blocks_before);
    CHECK(pmem_free_pages() == pages_before);
    free(memory);
    return check_result("vfs");
}
