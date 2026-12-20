#ifndef PIMIX_OVERLAY_SYS_SYSMACROS_H
#define PIMIX_OVERLAY_SYS_SYSMACROS_H

// picolibc's <sys/stat.h> has major() and minor() for programs that ask for BSD extensions;
// these are the same split, for the rest and for making a number from its halves.
#include <sys/stat.h>

#define __pimix_dev_shift ((sizeof(dev_t) >> 1) << 3)
#ifndef major
#define major(dev) ((dev) >> __pimix_dev_shift)
#endif
#ifndef minor
#define minor(dev) ((dev) & (((dev_t)1 << __pimix_dev_shift) - 1))
#endif
#ifndef makedev
#define makedev(major, minor) ((dev_t)(major) << __pimix_dev_shift | (dev_t)(minor))
#endif

#endif
