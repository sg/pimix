#ifndef PIMIX_OVERLAY_SYS_SYSLIMITS_H
#define PIMIX_OVERLAY_SYS_SYSLIMITS_H

// picolibc's header, which <limits.h> includes, with the limits it leaves to the system.
#include_next <sys/syslimits.h>

#define HOST_NAME_MAX 64
#define NZERO         20

#endif
