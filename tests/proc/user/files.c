// Files, directories, pipes and devices as a program sees them through the C library, and
// what the kernel does when a program hands it an address it may not use.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#include <pimix/abi.h>

long __sys_read(int fd, void *buf, size_t n);
long __sys_write(int fd, const void *buf, size_t n);
long __sys_open(const char *path, int flags, unsigned mode);
long __sys_fstat(int fd, void *st);
long __sys_stat(const char *path, void *st, int flags);
long __sys_pipe(int *fds);
long __sys_getcwd(char *buf, size_t n);
long __sys_readlink(const char *path, char *buf, size_t n);
long __sys_lseek(int fd, int64_t *offset, int whence);
long __sys_clock_gettime(int clock, void *ts);
long __sys_waitpid(int pid, int *status, int options);
long __sys_getdents(int fd, void *buf, size_t n);
long __sys_nanosleep(const void *req, void *rem);
long __sys_spawn(const char *path, char *const argv[], char *const envp[], const void *actions, unsigned count);

static int failures;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            failures++;                                                               \
            printf("FAIL files: %s (line %d, errno %d)\n", #cond, __LINE__, errno);   \
        }                                                                             \
    } while (0)

// True if the call failed with the given error.
#define FAILS(call, error) (errno = 0, (call) == -1 && errno == (error))

static void test_stdio(void)
{
    char line[64];
    struct stat st;
    FILE *f = fopen("lines.txt", "w");

    CHECK(f != NULL);
    for (int i = 0; i < 200; i++)
        CHECK(fprintf(f, "line number %d\n", i) > 0);
    CHECK(fclose(f) == 0);
    CHECK(stat("lines.txt", &st) == 0 && st.st_size == 10 * 14 + 90 * 15 + 100 * 16 && S_ISREG(st.st_mode));
    CHECK((st.st_mode & 0777) == 0644 && st.st_nlink == 1 && st.st_uid == 0);

    f = fopen("lines.txt", "r");
    CHECK(f != NULL);
    for (int i = 0; i < 200; i++) {
        char expected[64];

        snprintf(expected, sizeof expected, "line number %d\n", i);
        CHECK(fgets(line, sizeof line, f) && strcmp(line, expected) == 0);
    }
    CHECK(fgets(line, sizeof line, f) == NULL && feof(f));
    CHECK(fseek(f, 14 * 3, SEEK_SET) == 0 && fgets(line, sizeof line, f) && strcmp(line, "line number 3\n") == 0);
    CHECK(ftell(f) == 14 * 4);
    CHECK(fclose(f) == 0);

    f = fopen("lines.txt", "a");
    CHECK(f && fputs("the end\n", f) >= 0 && fclose(f) == 0);
    f = fopen("lines.txt", "r+");
    CHECK(f && fseek(f, -8, SEEK_END) == 0 && fgets(line, sizeof line, f) && strcmp(line, "the end\n") == 0);
    CHECK(f && fclose(f) == 0);
    CHECK(fopen("missing/file", "r") == NULL && errno == ENOENT);
    CHECK(remove("lines.txt") == 0 && FAILS(stat("lines.txt", &st), ENOENT));
}

static void test_descriptors(void)
{
    char buf[64];
    struct stat st;
    int fd = open("data", O_RDWR | O_CREAT | O_EXCL, 0600);

    CHECK(fd >= 3);
    CHECK(FAILS(open("data", O_RDWR | O_CREAT | O_EXCL, 0600), EEXIST));
    CHECK(write(fd, "0123456789", 10) == 10);
    CHECK(lseek(fd, 0, SEEK_CUR) == 10 && lseek(fd, -4, SEEK_END) == 6 && read(fd, buf, 10) == 4);
    CHECK(memcmp(buf, "6789", 4) == 0);
    CHECK(pread(fd, buf, 3, 1) == 3 && memcmp(buf, "123", 3) == 0);
    CHECK(pwrite(fd, "xy", 2, 20) == 2 && fstat(fd, &st) == 0 && st.st_size == 22);
    CHECK(pread(fd, buf, 12, 10) == 12 && memcmp(buf, "\0\0\0\0\0\0\0\0\0\0xy", 12) == 0);
    CHECK(ftruncate(fd, 4) == 0 && lseek(fd, 0, SEEK_END) == 4);
    CHECK(truncate("data", 2) == 0 && lseek(fd, 0, SEEK_END) == 2);
    CHECK(FAILS(lseek(fd, -3, SEEK_SET), EINVAL));

    int copy = dup(fd);
    CHECK(copy > fd && lseek(copy, 1, SEEK_SET) == 1 && lseek(fd, 0, SEEK_CUR) == 1);
    CHECK(dup2(fd, 20) == 20 && read(20, buf, 5) == 1 && buf[0] == '1');
    CHECK(fcntl(fd, F_GETFD) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(fcntl(20, F_GETFD) == 0);
    CHECK((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDWR);
    int high = fcntl(fd, F_DUPFD_CLOEXEC, 25);
    CHECK(high == 25 && fcntl(high, F_GETFD) == FD_CLOEXEC);
    CHECK(close(copy) == 0 && close(20) == 0 && close(high) == 0 && close(fd) == 0);
    CHECK(FAILS(close(fd), EBADF) && FAILS(read(fd, buf, 1), EBADF) && FAILS(write(77, buf, 1), EBADF));
    CHECK(FAILS(dup(-1), EBADF) && FAILS(fcntl(fd, F_GETFD), EBADF));

    fd = open("data", O_WRONLY | O_APPEND);
    CHECK(write(fd, "+", 1) == 1 && FAILS(read(fd, buf, 1), EBADF) && close(fd) == 0);
    fd = open("data", O_RDONLY);
    CHECK(read(fd, buf, sizeof buf) == 3 && memcmp(buf, "01+", 3) == 0 && FAILS(write(fd, "x", 1), EBADF));
    CHECK(close(fd) == 0);

    // more than fits in a page or two, in pieces of a size that does not divide them
    enum { SIZE = 30000 };
    uint8_t *out = malloc(SIZE), *in = malloc(SIZE);
    CHECK(out && in);
    for (int i = 0; i < SIZE; i++)
        out[i] = (uint8_t)(i * 31 + i / 253);
    fd = open("big", O_RDWR | O_CREAT | O_TRUNC, 0644);
    for (int done = 0; done < SIZE; done += 1234)
        CHECK(write(fd, out + done, SIZE - done < 1234 ? SIZE - done : 1234) > 0);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    for (int done = 0; done < SIZE; done += 777)
        CHECK(read(fd, in + done, SIZE - done < 777 ? SIZE - done : 777) > 0);
    CHECK(memcmp(in, out, SIZE) == 0 && read(fd, in, 1) == 0);
    CHECK(close(fd) == 0 && unlink("big") == 0 && unlink("data") == 0);
    free(out);
    free(in);
}

static void test_names(void)
{
    char buf[PATH_MAX], here[PATH_MAX];
    struct stat st, st2;
    mode_t old = umask(027);

    CHECK(getcwd(here, sizeof here) == here);
    CHECK(mkdir("sub", 0777) == 0 && stat("sub", &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0750);
    umask(old);
    CHECK(FAILS(mkdir("sub", 0777), EEXIST) && FAILS(mkdir("no/sub", 0777), ENOENT));
    CHECK(chdir("sub") == 0 && getcwd(buf, sizeof buf) && strlen(buf) == strlen(here) + 4);
    CHECK(strcmp(buf + strlen(here), "/sub") == 0);
    char *allocated = getcwd(NULL, 0);
    CHECK(allocated && strcmp(allocated, buf) == 0);
    free(allocated);
    CHECK(FAILS(getcwd(buf, 2) ? 0 : -1, ERANGE));

    FILE *f = fopen("one", "w");
    CHECK(f && fputs("first", f) >= 0 && fclose(f) == 0);
    CHECK(rename("one", "two") == 0 && FAILS(stat("one", &st), ENOENT) && stat("two", &st) == 0 && st.st_size == 5);
    CHECK(link("two", "three") == 0 && stat("three", &st2) == 0 && st2.st_ino == st.st_ino && st2.st_nlink == 2);
    CHECK(symlink("two", "link") == 0 && lstat("link", &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(stat("link", &st) == 0 && S_ISREG(st.st_mode));
    CHECK(readlink("link", buf, sizeof buf) == 3 && memcmp(buf, "two", 3) == 0);
    CHECK(FAILS(readlink("two", buf, sizeof buf), EINVAL));
    CHECK(symlink("nowhere", "dangling") == 0 && FAILS(stat("dangling", &st), ENOENT));
    CHECK(FAILS(open("link", O_RDONLY | O_NOFOLLOW), ELOOP));

    char *resolved = realpath("../sub/./link", NULL);
    CHECK(resolved && strlen(resolved) == strlen(here) + 8 && strcmp(resolved + strlen(here), "/sub/two") == 0);
    free(resolved);
    CHECK(realpath("dangling", buf) == NULL && errno == ENOENT);
    CHECK(realpath("/", buf) == buf && strcmp(buf, "/") == 0);
    CHECK(realpath("/dev/../dev/null", buf) == buf && strcmp(buf, "/dev/null") == 0);

    CHECK(chmod("two", 0400) == 0 && stat("two", &st) == 0 && (st.st_mode & 07777) == 0400);
    CHECK(access("two", F_OK) == 0 && access("two", R_OK) == 0 && FAILS(access("two", X_OK), EACCES));
    CHECK(FAILS(access("none", F_OK), ENOENT));
    struct utimbuf times = { .actime = 1000000000, .modtime = 1500000000 };
    CHECK(utime("two", &times) == 0 && stat("two", &st) == 0 && st.st_mtime == 1500000000 && st.st_atime == 1000000000);
    struct timespec omit[2] = { { .tv_nsec = UTIME_OMIT }, { .tv_sec = 1600000000 } };
    CHECK(utimensat(AT_FDCWD, "two", omit, 0) == 0 && stat("two", &st) == 0);
    CHECK(st.st_mtime == 1600000000 && st.st_atime == 1000000000);

    // the directory as readdir() gives it, entry types included
    CHECK(mkdir("dir", 0755) == 0);
    DIR *d = opendir(".");
    CHECK(d != NULL);
    for (int round = 0; d && round < 2; round++) {
        int seen = 0, count = 0;
        struct dirent *e;

        while ((e = readdir(d)) != NULL) {
            static const struct {
                const char *name;
                unsigned char type;
            } expected[] = { { ".", DT_DIR }, { "..", DT_DIR }, { "two", DT_REG }, { "three", DT_REG },
                             { "link", DT_LNK }, { "dangling", DT_LNK }, { "dir", DT_DIR } };

            count++;
            for (unsigned i = 0; i < sizeof expected / sizeof expected[0]; i++)
                if (strcmp(e->d_name, expected[i].name) == 0 && e->d_type == expected[i].type && e->d_ino != 0)
                    seen |= 1 << i;
        }
        CHECK(seen == 0x7f && count == 7);
        rewinddir(d);
    }
    CHECK(d && dirfd(d) >= 3 && closedir(d) == 0);
    CHECK(opendir("two") == NULL && errno == ENOTDIR);
    CHECK(opendir("none") == NULL && errno == ENOENT);

    CHECK(FAILS(rmdir("two"), ENOTDIR) && FAILS(unlink("dir"), EISDIR) && remove("dir") == 0);
    CHECK(unlink("two") == 0 && unlink("three") == 0 && unlink("link") == 0 && unlink("dangling") == 0);
    CHECK(chdir("..") == 0 && FAILS(rmdir("."), EINVAL) && rmdir("sub") == 0);
    CHECK(getcwd(buf, sizeof buf) && strcmp(buf, here) == 0);
}

static void test_pipes_and_devices(void)
{
    char buf[64];
    struct stat st;
    int fds[2];

    CHECK(pipe(fds) == 0 && fstat(fds[0], &st) == 0 && S_ISFIFO(st.st_mode));
    CHECK(write(fds[1], "through", 7) == 7 && read(fds[0], buf, sizeof buf) == 7 && memcmp(buf, "through", 7) == 0);
    CHECK(FAILS(lseek(fds[0], 0, SEEK_SET), ESPIPE));
    CHECK(fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0 && FAILS(read(fds[0], buf, 1), EAGAIN));
    CHECK(close(fds[1]) == 0 && read(fds[0], buf, 1) == 0 && close(fds[0]) == 0);
    CHECK(pipe(fds) == 0 && close(fds[0]) == 0 && FAILS(write(fds[1], "x", 1), EPIPE) && close(fds[1]) == 0);

    int fd = open("/dev/null", O_RDWR);
    CHECK(fd >= 0 && write(fd, buf, sizeof buf) == sizeof buf && read(fd, buf, sizeof buf) == 0);
    CHECK(fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && close(fd) == 0);
    fd = open("/dev/zero", O_RDONLY);
    memset(buf, 'x', sizeof buf);
    CHECK(read(fd, buf, sizeof buf) == sizeof buf && buf[0] == 0 && buf[63] == 0 && close(fd) == 0);
    CHECK(FAILS(open("/dev/nothing", O_RDONLY), ENOENT));
    // the standard output of these tests is the kernel log, which is a device but no terminal
    CHECK(FAILS(isatty(1) ? 0 : -1, ENOTTY) && FAILS(isatty(fds[0]) ? 0 : -1, EBADF));
}

static void test_time(void)
{
    struct timespec before, after, real;
    struct timeval tv;

    CHECK(clock_gettime(CLOCK_MONOTONIC, &before) == 0);
    CHECK(usleep(30000) == 0);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &after) == 0);
    long long us = (after.tv_sec - before.tv_sec) * 1000000ll + (after.tv_nsec - before.tv_nsec) / 1000;
    CHECK(us >= 30000 && us < 200000);

    // a clock that has never been set starts from 2026
    CHECK(clock_gettime(CLOCK_REALTIME, &real) == 0 && real.tv_sec >= 1767225600);
    CHECK(gettimeofday(&tv, NULL) == 0 && tv.tv_sec >= real.tv_sec && tv.tv_sec <= real.tv_sec + 1);
    CHECK(time(NULL) >= real.tv_sec);
    CHECK(FAILS(clock_gettime((clockid_t)99, &real), EINVAL));
}

// The kernel must refuse to read or write for a program where the program itself may not:
// its own memory, addresses with nothing at them, and for writing, the flash.
static void test_addresses(void)
{
    static const uintptr_t bad[] = {
        0,          // nothing there
        0x20000000, // the kernel's memory
        0x20040000,
        0x40070000, // a peripheral
        0xe000ed00, // the processor's own registers
        0x117ffffc, // the last word of the program memory, with the rest of the buffer beyond it
    };
    void *flash = (void *)0x10001000;
    int fds[2];
    int fd = open("target", O_RDWR | O_CREAT, 0644);

    CHECK(fd >= 0 && write(fd, "0123456789abcdef", 16) == 16);
    CHECK(pipe(fds) == 0);
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        void *p = (void *)bad[i];

        CHECK(lseek(fd, 0, SEEK_SET) == 0);
        CHECK(__sys_read(fd, p, 16) == -EFAULT);
        CHECK(__sys_write(fd, p, 16) == -EFAULT);
        CHECK(__sys_write(1, p, 16) == -EFAULT);
        CHECK(__sys_fstat(fd, p) == -EFAULT);
        CHECK(__sys_stat("target", p, 0) == -EFAULT);
        CHECK(__sys_pipe(p) == -EFAULT);
        CHECK(__sys_getcwd(p, 16) == -EFAULT);
        CHECK(__sys_readlink("target", p, 16) == -EFAULT);
        CHECK(__sys_lseek(fd, p, SEEK_SET) == -EFAULT);
        CHECK(__sys_clock_gettime(CLOCK_REALTIME, p) == -EFAULT);
        CHECK(__sys_getdents(fd, p, 16) == -EFAULT);
        CHECK(__sys_nanosleep(p, NULL) == -EFAULT);
        // the last address is left out of the checks on strings, because what is there may
        // well end in a zero byte and so be a string
        if (i < 5) {
            CHECK(__sys_open(p, O_RDONLY, 0) == -EFAULT);
            CHECK(__sys_stat(p, flash, 0) == -EFAULT);
            CHECK(__sys_spawn(p, NULL, NULL, NULL, 0) == -EFAULT);
            CHECK(__sys_spawn("/bin/show", NULL, NULL, p, 1) == -EFAULT);
        }
        // and a null pointer is left out where it means that there are no arguments
        if (i > 0 && i < 5) {
            char *argv[] = { p, NULL };

            CHECK(__sys_spawn("/bin/show", argv, NULL, NULL, 0) == -EFAULT);
            CHECK(__sys_spawn("/bin/show", p, NULL, NULL, 0) == -EFAULT);
            CHECK(__sys_spawn("/bin/show", NULL, p, NULL, 0) == -EFAULT);
        }
    }
    CHECK(__sys_waitpid(-1, (int *)0x20000000, 0) == -EFAULT);

    // flash may be read from but never read into
    CHECK(__sys_write(fds[1], flash, 16) == 16);
    CHECK(__sys_read(fds[0], flash, 16) == -EFAULT);
    CHECK(__sys_fstat(fd, flash) == -EFAULT);
    char buf[16];
    CHECK(read(fds[0], buf, 16) == 16 && memcmp(buf, flash, 16) == 0);
    // nothing asked for is nothing to check
    CHECK(__sys_read(fd, NULL, 0) == 0 && __sys_write(fd, NULL, 0) == 0);

    CHECK(close(fds[0]) == 0 && close(fds[1]) == 0 && close(fd) == 0 && unlink("target") == 0);
}

int main(void)
{
    char dir[32];

    setvbuf(stdout, NULL, _IOLBF, 0);
    snprintf(dir, sizeof dir, "/tmp/files.%d", (int)getpid());
    CHECK(mkdir(dir, 0755) == 0 && chdir(dir) == 0);

    test_stdio();
    test_descriptors();
    test_names();
    test_pipes_and_devices();
    test_time();
    test_addresses();

    CHECK(chdir("/") == 0 && rmdir(dir) == 0);
    printf("files: %d failures\n", failures);
    return failures != 0;
}
