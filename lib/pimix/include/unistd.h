#ifndef PIMIX_OVERLAY_UNISTD_H
#define PIMIX_OVERLAY_UNISTD_H

#include_next <unistd.h>

// left out of the C library's header
int getgroups(int room, gid_t groups[]);

#endif
