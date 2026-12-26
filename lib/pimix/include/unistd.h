#ifndef PIMIX_OVERLAY_UNISTD_H
#define PIMIX_OVERLAY_UNISTD_H

#include_next <unistd.h>

// left out of the C library's header
int getgroups(int room, gid_t groups[]);
int setresuid(uid_t real, uid_t effective, uid_t saved);
int setresgid(gid_t real, gid_t effective, gid_t saved);

// Pimix's own: what sync() does, and -1 with EIO if anything written since this was last called
// could not be put on its device, by whichever program it was written.
int sync_all(void);

#endif
