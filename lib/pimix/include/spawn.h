#ifndef PIMIX_OVERLAY_SPAWN_H
#define PIMIX_OVERLAY_SPAWN_H

#include_next <spawn.h>

#ifdef __cplusplus
extern "C" {
#endif

// The new process starts a session of its own.
#define POSIX_SPAWN_SETSID      0x80
// The new process's group is put in the foreground of the terminal given to
// posix_spawnattr_tcsetpgrp_np(), before the new program runs; as in the GNU C library.
#define POSIX_SPAWN_TCSETPGROUP 0x100

int posix_spawnattr_tcsetpgrp_np(posix_spawnattr_t *attr, int fd);
int posix_spawnattr_tcgetpgrp_np(const posix_spawnattr_t *__restrict attr, int *__restrict fd);

#ifdef __cplusplus
}
#endif

#endif
