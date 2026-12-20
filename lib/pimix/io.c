#include <sys/types.h>
#include <unistd.h>

#include "sys.h"

ssize_t write(int fd, const void *buf, size_t n)
{
    return (ssize_t)__result(__sys_write(fd, buf, n));
}

ssize_t read(int fd, void *buf, size_t n)
{
    (void)fd;
    (void)buf;
    (void)n;
    errno = ENOSYS;
    return -1;
}

off_t lseek(int fd, off_t offset, int whence)
{
    (void)fd;
    (void)offset;
    (void)whence;
    errno = ESPIPE;
    return -1;
}

int close(int fd)
{
    (void)fd;
    return 0;
}
