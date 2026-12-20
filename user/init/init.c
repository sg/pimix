// The first program. It runs /etc/rc once, then keeps a shell on the console for as long as
// the system is up, and waits for the programs whose parents ended before they did.

#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define SHELL "/bin/sh"

static char *const environment[] = {
    "HOME=/root", "PATH=/bin", "SHELL=" SHELL, "TERM=vt100", "USER=root", "LOGNAME=root", NULL,
};

static void say(const char *what, const char *why)
{
    char line[160];
    int len = snprintf(line, sizeof line, "init: %s: %s\n", what, why);

    write(2, line, (size_t)len);
}

static pid_t start(char *const argv[])
{
    pid_t pid;
    int err = posix_spawn(&pid, SHELL, NULL, NULL, argv, environment);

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
        pid_t rc = start((char *[]){ "sh", "/etc/rc", NULL });

        if (rc > 0)
            wait_for(rc);
    }
    for (;;) {
        if (chdir("/root") < 0)
            chdir("/");
        // the dash makes it read /etc/profile, as a shell someone has logged in to does
        pid_t shell = start((char *[]){ "-sh", NULL });

        if (shell > 0)
            wait_for(shell);
        else
            sleep(5);
    }
}
