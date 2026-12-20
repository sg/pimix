// The first program. It runs /etc/rc once, then keeps a shell on the console for as long as
// the system is up, and waits for the programs whose parents ended before they did.

#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define SHELL   "/bin/sh"
#define CONSOLE "/dev/console"

static char *const environment[] = {
    "HOME=/root", "PATH=/bin", "SHELL=" SHELL, "TERM=vt100", "USER=root", "LOGNAME=root", NULL,
};

static void say(const char *what, const char *why)
{
    char line[160];
    int len = snprintf(line, sizeof line, "init: %s: %s\n", what, why);

    write(2, line, (size_t)len);
}

// Starts the shell. One that someone is to type at gets a session of its own, and the console
// as that session's controlling terminal, which is what makes the interrupt key work in it.
static pid_t start(char *const argv[], int login)
{
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    pid_t pid = -1;
    int err = posix_spawn_file_actions_init(&actions);

    if (!err) {
        err = posix_spawnattr_init(&attr);
        if (err)
            posix_spawn_file_actions_destroy(&actions);
    }
    if (!err && login) {
        // the first terminal a session's leader opens becomes the session's
        err = posix_spawn_file_actions_addopen(&actions, 0, CONSOLE, O_RDWR, 0);
        if (!err)
            err = posix_spawn_file_actions_adddup2(&actions, 0, 1);
        if (!err)
            err = posix_spawn_file_actions_adddup2(&actions, 0, 2);
        if (!err)
            err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
    }
    if (!err) {
        err = posix_spawn(&pid, SHELL, &actions, &attr, argv, environment);
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
    }
    if (err) {
        say(SHELL, strerror(err));
        return -1;
    }
    return pid;
}

// Waits until the process has ended, taking note of any others that end meanwhile.
static void wait_for(pid_t pid)
{
    for (;;) {
        pid_t ended = wait(NULL);

        if (ended == pid || (ended < 0 && errno != EINTR))
            return;
    }
}

int main(void)
{
    if (access("/etc/rc", R_OK) == 0) {
        pid_t rc = start((char *[]){ "sh", "/etc/rc", NULL }, 0);

        if (rc > 0)
            wait_for(rc);
    }
    for (;;) {
        if (chdir("/root") < 0)
            chdir("/");
        // the dash makes it read /etc/profile, as a shell someone has logged in to does
        pid_t shell = start((char *[]){ "-sh", NULL }, 1);

        if (shell > 0)
            wait_for(shell);
        else
            sleep(5);
    }
}
