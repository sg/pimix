#ifndef PIMIX_SH_EXEC_H
#define PIMIX_SH_EXEC_H

#include <sys/types.h>

#include "sh.h"

#define SAVED_MAX 24

// The descriptors a command has redirected, and copies of what they were, to put back.
struct saved_fds {
    struct {
        int fd;
        int copy;
    } saved[SAVED_MAX];
    int count;
};

void fds_save(struct saved_fds *s, int fd);
void fds_restore(struct saved_fds *s);
// Carries out redirections; returns -1, with none of them left in force, if one failed.
int redirs_apply(const struct redir *r, struct saved_fds *s);

// The status a shell gives a command from what waitpid() said of it.
int status_of(int wait_status);
int wait_for(pid_t pid);
// Waits for every command started with & that has not been waited for.
int wait_all(void);
int job_known(pid_t pid);
// Takes note of the commands started with & that have ended.
void jobs_reap(void);

#endif
