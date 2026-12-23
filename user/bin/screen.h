// What the programs that change how the PicoCalc's screen looks have in common.

#ifndef PIMIX_SCREEN_H
#define PIMIX_SCREEN_H

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

// Makes a request that is for all the screen's terminals through the one the program is run
// from, since a user may open only the one they logged in on. From the serial port, through
// the first.
static int screen_ioctl(unsigned long request, void *arg)
{
    int done = -1;

    errno = ENOTTY;
    for (int fd = 0; fd <= 2 && done < 0 && (errno == ENOTTY || errno == EBADF); fd++)
        done = ioctl(fd, request, arg);
    if (done < 0 && (errno == ENOTTY || errno == EBADF)) {
        int screen = open("/dev/tty0", O_RDWR | O_NOCTTY);

        if (screen >= 0) {
            done = ioctl(screen, request, arg);
            close(screen);
        }
    }
    return done;
}

#endif
