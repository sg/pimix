#ifndef PIMIX_OVERLAY_SYS_STAT_H
#define PIMIX_OVERLAY_SYS_STAT_H

// picolibc's header, with what it leaves out and Pimix provides.
#include_next <sys/stat.h>

// In the nanoseconds of a time passed to utimensat(): set this time to now, or leave it alone.
#define UTIME_NOW  ((long)-1)
#define UTIME_OMIT ((long)-2)

#endif
