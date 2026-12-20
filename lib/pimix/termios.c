#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "sys.h"

// picolibc's struct termios and the kernel's are laid out alike, which abi_check.c verifies.

int tcgetattr(int fd, struct termios *t)
{
    return (int)__result(__sys_ioctl(fd, PIMIX_TCGETS, t));
}

int tcsetattr(int fd, int when, const struct termios *t)
{
    if (when < TCSANOW || when > TCSAFLUSH) {
        errno = EINVAL;
        return -1;
    }
    return (int)__result(__sys_ioctl(fd, PIMIX_TCSETS + (unsigned long)when, (void *)t));
}

int tcdrain(int fd)
{
    return (int)__result(__sys_ioctl(fd, PIMIX_TCDRAIN, NULL));
}

int tcflush(int fd, int which)
{
    return (int)__result(__sys_ioctl(fd, PIMIX_TCFLSH, (void *)(uintptr_t)which));
}

// The UART has no lines for stopping the other end, and a break is of no use to it.
int tcflow(int fd, int action)
{
    (void)action;
    return isatty(fd) ? 0 : -1;
}

int tcsendbreak(int fd, int duration)
{
    (void)duration;
    return isatty(fd) ? 0 : -1;
}

speed_t cfgetispeed(const struct termios *t)
{
    return t->c_ispeed;
}

speed_t cfgetospeed(const struct termios *t)
{
    return t->c_ospeed;
}

int cfsetispeed(struct termios *t, speed_t speed)
{
    t->c_ispeed = speed;
    return 0;
}

int cfsetospeed(struct termios *t, speed_t speed)
{
    t->c_ospeed = speed;
    return 0;
}

void cfmakeraw(struct termios *t)
{
    t->c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    t->c_oflag &= ~(tcflag_t)OPOST;
    t->c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    t->c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
    t->c_cflag |= CS8;
    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;
}

// A terminal is what answers a request for terminal settings.
int isatty(int fd)
{
    struct termios t;

    return tcgetattr(fd, &t) == 0;
}

pid_t tcgetpgrp(int fd)
{
    int32_t group = 0;

    return __result(__sys_ioctl(fd, PIMIX_TIOCGPGRP, &group)) < 0 ? -1 : (pid_t)group;
}

int tcsetpgrp(int fd, pid_t group)
{
    int32_t value = group;

    return (int)__result(__sys_ioctl(fd, PIMIX_TIOCSPGRP, &value));
}

pid_t tcgetsid(int fd)
{
    int32_t session = 0;

    return __result(__sys_ioctl(fd, PIMIX_TIOCGSID, &session)) < 0 ? -1 : (pid_t)session;
}
