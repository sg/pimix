#ifndef PIMIX_CORE_CRED_H
#define PIMIX_CORE_CRED_H

#include <stdint.h>

// Who a process is. It has two users: the one who started it, and the one it acts as, who
// is another while it runs a program whose file has the set-user-id bit. Groups likewise.
struct cred {
    uint32_t uid, euid;
    uint32_t gid, egid;
};

// Those of the process now running; root's for a task that is the kernel's own.
const struct cred *cred_current(void);

static inline int cred_root(void)
{
    return cred_current()->euid == 0;
}

#endif
