#include <fcntl.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "sys.h"

int open(const char *path, int flags, ...)
{
    unsigned mode = 0;

    if (flags & O_CREAT) {
        va_list ap;

        va_start(ap, flags);
        mode = va_arg(ap, unsigned);
        va_end(ap);
    }
    return (int)__result(__sys_openat(AT_FDCWD, path, flags, mode));
}

int openat(int dirfd, const char *path, int flags, ...)
{
    unsigned mode = 0;

    if (flags & O_CREAT) {
        va_list ap;

        va_start(ap, flags);
        mode = va_arg(ap, unsigned);
        va_end(ap);
    }
    return (int)__result(__sys_openat(dirfd, path, flags, mode));
}

int close(int fd)
{
    return (int)__result(__sys_close(fd));
}

ssize_t read(int fd, void *buf, size_t n)
{
    return (ssize_t)__result(__sys_read(fd, buf, n));
}

ssize_t write(int fd, const void *buf, size_t n)
{
    return (ssize_t)__result(__sys_write(fd, buf, n));
}

ssize_t pread(int fd, void *buf, size_t n, off_t offset)
{
    return (ssize_t)__result(__sys_pread(fd, buf, n, (uint32_t)offset, (uint32_t)((uint64_t)offset >> 32)));
}

ssize_t pwrite(int fd, const void *buf, size_t n, off_t offset)
{
    return (ssize_t)__result(__sys_pwrite(fd, buf, n, (uint32_t)offset, (uint32_t)((uint64_t)offset >> 32)));
}

off_t lseek(int fd, off_t offset, int whence)
{
    int64_t position = offset;

    if (__result(__sys_lseek(fd, &position, whence)) < 0)
        return -1;
    return (off_t)position;
}

int dup(int fd)
{
    return (int)__result(__sys_dup(fd));
}

int dup2(int from, int to)
{
    return (int)__result(__sys_dup2(from, to));
}

int pipe(int fds[2])
{
    return (int)__result(__sys_pipe(fds));
}

int fcntl(int fd, int cmd, ...)
{
    va_list ap;

    va_start(ap, cmd);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);
    return (int)__result(__sys_fcntl(fd, cmd, arg));
}

int ioctl(int fd, unsigned long request, void *arg)
{
    return (int)__result(__sys_ioctl(fd, request, arg));
}

int ftruncate(int fd, off_t length)
{
    return (int)__result(__sys_ftruncate(fd, (uint32_t)length, (uint32_t)((uint64_t)length >> 32)));
}

// Returns once what has been written to the file is on the device it is kept on.
int fsync(int fd)
{
    return (int)__result(__sys_fsync(fd));
}

int fdatasync(int fd)
{
    return fsync(fd);
}

void sync(void)
{
    __sys_sync();
}

int sync_all(void)
{
    return (int)__result(__sys_sync());
}
