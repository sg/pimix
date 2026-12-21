#ifndef PIMIX_FS_POLL_H
#define PIMIX_FS_POLL_H

#include "pimix/abi.h"

// Waits until one of the calling process's files is ready for what was asked of it, for
// timeout_ms milliseconds at most, or for ever if that is negative. Returns how many are
// ready, or -EINTR.
long vfs_poll(struct pimix_pollfd *fds, unsigned count, int timeout_ms);

// For whatever a file is made of: something that file_ops.poll reports has changed. May be
// called from an interrupt handler.
void poll_notify(void);

#endif
