#ifndef PIMIX_OVERLAY_SYS_STAT_H
#define PIMIX_OVERLAY_SYS_STAT_H

// picolibc's header, with what it leaves out and Pimix provides.
#include_next <sys/stat.h>

// In the nanoseconds of a time passed to utimensat(): set this time to now, or leave it alone.
#define UTIME_NOW  ((long)-1)
#define UTIME_OMIT ((long)-2)

// picolibc has major() and minor() and leaves this out.
#if !defined(makedev) && defined(__make_dev)
#define makedev(major, minor) __make_dev(major, minor)
#endif

#endif
