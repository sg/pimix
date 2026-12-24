#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sys.h"

extern char **environ;

struct __posix_spawn_file_actions {
    unsigned count;
    struct pimix_spawn_action action[PIMIX_SPAWN_ACTIONS_MAX];
    // copies of the paths to open, which the caller need not keep
    char *path[PIMIX_SPAWN_ACTIONS_MAX];
};

struct __posix_spawnattr {
    short flags;
    pid_t pgroup;
    sigset_t sigmask;
    sigset_t sigdefault;
    // the terminal to put the new process's group in the foreground of
    int tty_fd;
    size_t memory;
};

int posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions)
{
    *actions = calloc(1, sizeof **actions);
    return *actions ? 0 : ENOMEM;
}

int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions)
{
    for (unsigned i = 0; i < (*actions)->count; i++)
        free((*actions)->path[i]);
    free(*actions);
    *actions = NULL;
    return 0;
}

static int add(posix_spawn_file_actions_t *actions, unsigned op, int fd, int newfd, const char *path, int oflag,
               mode_t mode)
{
    struct __posix_spawn_file_actions *a = *actions;

    if (fd < 0 || newfd < 0)
        return EBADF;
    if (a->count == PIMIX_SPAWN_ACTIONS_MAX)
        return ENOMEM;
    if (path) {
        a->path[a->count] = strdup(path);
        if (!a->path[a->count])
            return ENOMEM;
    }
    a->action[a->count] = (struct pimix_spawn_action){
        .op = op, .fd = fd, .newfd = newfd, .path = a->path[a->count], .oflag = (uint32_t)oflag, .mode = mode,
    };
    a->count++;
    return 0;
}

int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *restrict actions, int fd, const char *restrict path,
                                     int oflag, mode_t mode)
{
    return add(actions, PIMIX_SPAWN_OPEN, fd, 0, path, oflag, mode);
}

int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions, int fd, int newfd)
{
    return add(actions, PIMIX_SPAWN_DUP2, fd, newfd, NULL, 0, 0);
}

int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *actions, int fd)
{
    return add(actions, PIMIX_SPAWN_CLOSE, fd, 0, NULL, 0, 0);
}

int posix_spawnattr_init(posix_spawnattr_t *attr)
{
    *attr = calloc(1, sizeof **attr);
    return *attr ? 0 : ENOMEM;
}

int posix_spawnattr_destroy(posix_spawnattr_t *attr)
{
    free(*attr);
    *attr = NULL;
    return 0;
}

int posix_spawnattr_setflags(posix_spawnattr_t *attr, short flags)
{
    (*attr)->flags = flags;
    return 0;
}

int posix_spawnattr_getflags(const posix_spawnattr_t *restrict attr, short *restrict flags)
{
    *flags = (*attr)->flags;
    return 0;
}

int posix_spawnattr_setpgroup(posix_spawnattr_t *attr, pid_t pgroup)
{
    (*attr)->pgroup = pgroup;
    return 0;
}

int posix_spawnattr_getpgroup(const posix_spawnattr_t *restrict attr, pid_t *restrict pgroup)
{
    *pgroup = (*attr)->pgroup;
    return 0;
}

// These return an error number and leave errno alone, unlike most of the library.
int posix_spawnattr_setsigmask(posix_spawnattr_t *restrict attr, const sigset_t *restrict mask)
{
    (*attr)->sigmask = *mask;
    return 0;
}

int posix_spawnattr_getsigmask(const posix_spawnattr_t *restrict attr, sigset_t *restrict mask)
{
    *mask = (*attr)->sigmask;
    return 0;
}

int posix_spawnattr_setsigdefault(posix_spawnattr_t *restrict attr, const sigset_t *restrict set)
{
    (*attr)->sigdefault = *set;
    return 0;
}

int posix_spawnattr_getsigdefault(const posix_spawnattr_t *restrict attr, sigset_t *restrict set)
{
    *set = (*attr)->sigdefault;
    return 0;
}

int posix_spawnattr_tcsetpgrp_np(posix_spawnattr_t *attr, int fd)
{
    (*attr)->tty_fd = fd;
    return 0;
}

int posix_spawnattr_setmemory_np(posix_spawnattr_t *attr, size_t bytes)
{
    (*attr)->memory = bytes;
    return 0;
}

int posix_spawnattr_tcgetpgrp_np(const posix_spawnattr_t *restrict attr, int *restrict fd)
{
    *fd = (*attr)->tty_fd;
    return 0;
}

int posix_spawn(pid_t *restrict pid, const char *restrict path, const posix_spawn_file_actions_t *actions,
                const posix_spawnattr_t *restrict attr, char *const argv[], char *const envp[])
{
    const struct __posix_spawn_file_actions *a = actions ? *actions : NULL;
    struct pimix_spawn_attr to;

    if (attr && *attr) {
        to.flags = (uint32_t)(unsigned short)(*attr)->flags;
        to.pgroup = (*attr)->pgroup;
        to.sigmask = (uint32_t)(*attr)->sigmask;
        to.sigdefault = (uint32_t)(*attr)->sigdefault;
        to.tty_fd = (*attr)->tty_fd;
        to.memory = (*attr)->memory;
    }
    long r = __sys_spawn(path, argv, envp, a ? a->action : NULL, a ? a->count : 0, attr && *attr ? &to : NULL);
    if (r < 0)
        return (int)-r;
    if (pid)
        *pid = (pid_t)r;
    return 0;
}

int posix_spawnp(pid_t *restrict pid, const char *restrict file, const posix_spawn_file_actions_t *actions,
                 const posix_spawnattr_t *restrict attr, char *const argv[], char *const envp[])
{
    const char *search = getenv("PATH");
    char candidate[PATH_MAX];
    int err = ENOENT;

    if (strchr(file, '/'))
        return posix_spawn(pid, file, actions, attr, argv, envp);
    if (!search)
        search = "/bin:/usr/bin";
    if (!*file)
        return ENOENT;

    for (const char *dir = search;; dir += strcspn(dir, ":") + 1) {
        size_t n = strcspn(dir, ":");

        if (n + 1 + strlen(file) < sizeof candidate) {
            // an empty entry in the list stands for the current directory
            memcpy(candidate, dir, n);
            candidate[n] = 0;
            strcat(candidate, n ? "/" : "");
            strcat(candidate, file);

            int got = posix_spawn(pid, candidate, actions, attr, argv, envp);
            if (got == 0)
                return 0;
            // a file that is there but cannot be run is worth reporting over one that is missing
            if (got != ENOENT && got != ENOTDIR)
                err = got;
        }
        if (!dir[n])
            break;
    }
    return err;
}

int execve(const char *path, char *const argv[], char *const envp[])
{
    return (int)__result(__sys_execve(path, argv, envp));
}

int system(const char *command)
{
    char *const argv[] = { "sh", "-c", (char *)command, NULL };
    pid_t pid;
    int status;

    if (!command)
        return access("/bin/sh", X_OK) == 0;
    int err = posix_spawn(&pid, "/bin/sh", NULL, NULL, argv, environ);
    if (err) {
        errno = err;
        return -1;
    }
    if (waitpid(pid, &status, 0) < 0)
        return -1;
    return status;
}

// The commands started by popen() that have not been waited for by pclose().
static struct piped {
    struct piped *next;
    FILE *stream;
    pid_t pid;
} *piped;

FILE *popen(const char *command, const char *mode)
{
    char *const argv[] = { "sh", "-c", (char *)command, NULL };
    posix_spawn_file_actions_t actions;
    int reading = mode[0] == 'r', fds[2];
    struct piped *p;

    if ((mode[0] != 'r' && mode[0] != 'w') || (mode[1] && mode[1] != 'e')) {
        errno = EINVAL;
        return NULL;
    }
    p = malloc(sizeof *p);
    if (!p)
        return NULL;
    if (pipe(fds) < 0) {
        free(p);
        return NULL;
    }
    // this end and those of earlier calls are not for the command to hold open
    int mine = fds[reading ? 0 : 1], theirs = fds[reading ? 1 : 0];
    fcntl(mine, F_SETFD, FD_CLOEXEC);

    int err = posix_spawn_file_actions_init(&actions);
    if (!err) {
        err = posix_spawn_file_actions_adddup2(&actions, theirs, reading ? 1 : 0);
        if (!err && theirs != (reading ? 1 : 0))
            err = posix_spawn_file_actions_addclose(&actions, theirs);
        if (!err)
            err = posix_spawn(&p->pid, "/bin/sh", &actions, NULL, argv, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    close(theirs);
    p->stream = err ? NULL : fdopen(mine, reading ? "r" : "w");
    if (!p->stream) {
        if (!err) {
            err = errno;
            close(mine);
            waitpid(p->pid, NULL, 0);
        } else {
            close(mine);
        }
        free(p);
        errno = err;
        return NULL;
    }
    p->next = piped;
    piped = p;
    return p->stream;
}

int pclose(FILE *stream)
{
    struct piped **at = &piped, *p;
    int status;

    while (*at && (*at)->stream != stream)
        at = &(*at)->next;
    p = *at;
    if (!p) {
        errno = ECHILD;
        return -1;
    }
    *at = p->next;
    pid_t pid = p->pid;
    free(p);
    fclose(stream);
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    return status;
}
