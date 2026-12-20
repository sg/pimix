#ifndef PIMIX_OVERLAY_STDIO_H
#define PIMIX_OVERLAY_STDIO_H

#include_next <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// picolibc declares rename() but not this.
int renameat(int from_fd, const char *from, int to_fd, const char *to);

#ifdef __cplusplus
}
#endif

#endif
