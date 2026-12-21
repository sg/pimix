#include <fcntl.h>
#include <pty.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "sys.h"

int posix_openpt(int flags)
{
    return open("/dev/ptmx", flags);
}

char *ptsname(int master)
{
    static char name[16];
    uint32_t number;

    if (ioctl(master, PIMIX_TIOCGPTN, &number) < 0)
        return NULL;
    snprintf(name, sizeof name, "/dev/pts/%u", (unsigned)number);
    return name;
}

int grantpt(int master)
{
    (void)master;
    return 0;
}

int unlockpt(int master)
{
    (void)master;
    return 0;
}

int openpty(int *master, int *slave, char *name, const struct termios *settings, const struct winsize *size)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    const char *path = m < 0 ? NULL : ptsname(m);
    int s = path ? open(path, O_RDWR | O_NOCTTY) : -1;

    if (s < 0) {
        if (m >= 0)
            close(m);
        return -1;
    }
    if (name)
        strcpy(name, path);
    if (settings)
        tcsetattr(s, TCSANOW, settings);
    if (size)
        ioctl(s, TIOCSWINSZ, (void *)(uintptr_t)size);
    *master = m;
    *slave = s;
    return 0;
}
