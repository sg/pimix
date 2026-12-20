#ifndef PIMIX_OVERLAY_SYS_WAIT_H
#define PIMIX_OVERLAY_SYS_WAIT_H

#include_next <sys/wait.h>

// picolibc has the first only for some of the standards a program can ask for, and not the
// second.
#ifndef WCONTINUED
#define WCONTINUED 4
#endif
#define WIFCONTINUED(w) ((w) == 0xffff)

#endif
