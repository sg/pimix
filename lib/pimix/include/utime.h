#ifndef PIMIX_OVERLAY_UTIME_H
#define PIMIX_OVERLAY_UTIME_H

// picolibc's header, which has the structure, with the function it leaves out.
#include_next <utime.h>

int utime(const char *path, const struct utimbuf *times);

#endif
