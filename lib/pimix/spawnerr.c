#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *posix_spawn_strerror_np(int error)
{
    static char said[80];
    char text[256];
    int fd = error == ENOMEM ? open("/proc/meminfo", O_RDONLY | O_CLOEXEC) : -1;
    ssize_t n = 0;

    if (fd >= 0) {
        n = read(fd, text, sizeof text - 1);
        close(fd);
    }
    text[n > 0 ? n : 0] = 0;

    const char *wanted = strstr(text, "MemWanted: "), *largest = strstr(text, "MemLargest: ");

    if (!wanted || !largest)
        return strerror(error);
    snprintf(said, sizeof said, "Not enough memory: it takes %d KB, and %d KB is free in one piece",
             atoi(wanted + strlen("MemWanted: ")), atoi(largest + strlen("MemLargest: ")));
    return said;
}
