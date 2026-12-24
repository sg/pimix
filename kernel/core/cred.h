#ifndef PIMIX_CORE_CRED_H
#define PIMIX_CORE_CRED_H

#include <stdint.h>

// Who a process is. It has two users: the one who started it, and the one it acts as, who
// is another while it runs a program whose file has the set-user-id bit. A third, the saved one,
// lets it act as somebody else for a while and then go back. Groups likewise.
#define CRED_GROUPS_MAX 8

struct cred {
    uint32_t uid, euid, suid;
    uint32_t gid, egid, sgid;
    // the other groups the user belongs to
    uint32_t groups[CRED_GROUPS_MAX];
    uint32_t group_count;
};

// Those of the process now running; root's for a task that is the kernel's own.
const struct cred *cred_current(void);

static inline int cred_root(void)
{
    return cred_current()->euid == 0;
}

static inline int cred_in_group(const struct cred *c, uint32_t gid)
{
    for (uint32_t i = 0; i < c->group_count; i++) {
        if (c->groups[i] == gid)
            return 1;
    }
    return 0;
}

#endif
