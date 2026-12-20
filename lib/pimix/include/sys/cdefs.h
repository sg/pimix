#ifndef _PIMIX_SYS_CDEFS_H
#define _PIMIX_SYS_CDEFS_H

// picolibc's header tests for this when compiling as C99, which compilers before GCC 14 lack
#ifndef __has_extension
#define __has_extension(x) 0
#endif

#include_next <sys/cdefs.h>

#endif
