// The calls picolibc expects from the operating system, reduced to what the trial needs.

#include <errno.h>
#include <stddef.h>
#include <sys/types.h>
#include <unistd.h>

int sys_write(int fd, const void *buf, unsigned len);

ssize_t write(int fd, const void *buf, size_t count)
{
    return sys_write(fd, buf, count);
}

ssize_t read(int fd, void *buf, size_t count)
{
    (void)fd;
    (void)buf;
    (void)count;
    return 0;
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

void *sbrk(ptrdiff_t increment)
{
    static char heap[8192];
    static size_t used;

    if (increment < 0 || (size_t)increment > sizeof heap - used) {
        errno = ENOMEM;
        return (void *)-1;
    }
    used += (size_t)increment;
    return heap + used - increment;
}

void _exit(int status)
{
    (void)status;
    for (;;)
        ;
}
