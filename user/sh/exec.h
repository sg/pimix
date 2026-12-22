#ifndef PIMIX_SH_EXEC_H
#define PIMIX_SH_EXEC_H

#include <sys/types.h>

#include "sh.h"

#define SAVED_MAX 24

// The descriptors a command has redirected, and copies of what they were, to put back. The
// list is made for the first of them, as commands run within commands and few redirect any.
struct saved_fds {
    struct {
        int fd;
        int copy;
    } *saved;
    int count;
};

void fds_save(struct saved_fds *s, int fd);
void fds_restore(struct saved_fds *s);
// Carries out redirections; returns -1, with none of them left in force, if one failed.
int redirs_apply(const struct redir *r, struct saved_fds *s);

// The status a shell gives a command from what waitpid() said of it; says so if a signal
// ended the command.
int status_of(int wait_status);
// Waits for a process that is not part of any job.
int wait_for(pid_t pid);

// A job is the processes of one command line: one program, or a pipeline of them.
struct job;
// Starts a job that the processes started next belong to, until job_launched(), job_finish()
// or job_background(). n is the command, for showing to the user.
struct job *job_begin(const struct node *n, int background);
void job_launched(void);
// The job that processes now started belong to, and a way to put one back.
struct job *job_launching(void);
void job_set_launching(struct job *j);
// Starts a program as part of the job being started, if there is one, with the signals and
// process group that suits it. Returns 0 or an errno value, as posix_spawn() does.
int shell_spawn(pid_t *pid, const char *path, char **argv, char **env);
// Waits for a job in the foreground and returns its status, or status if none of its
// processes could be started.
int job_finish(struct job *j, int status);
// Leaves a job to run in the background.
int job_background(struct job *j, int status);
// Takes note of the processes that have ended, stopped or been continued.
void jobs_reap(void);
// Tells the user of the jobs whose state has changed.
void jobs_notify(void);

#endif
