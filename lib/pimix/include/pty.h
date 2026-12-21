#ifndef PIMIX_PTY_H
#define PIMIX_PTY_H

#include <sys/ioctl.h>
#include <termios.h>

// Opens a new pseudo terminal: *master is the end a program such as telnetd keeps, and *slave
// the terminal itself, whose path is stored at name if that is not NULL and has room for 16
// bytes. The settings and the size are given to the terminal if they are not NULL. Returns 0,
// or -1 with errno set.
int openpty(int *master, int *slave, char *name, const struct termios *settings, const struct winsize *size);

// The same in the pieces POSIX has: the master, then the path of its terminal, which the next
// call overwrites. grantpt() and unlockpt() have nothing to do here.
int posix_openpt(int flags);
char *ptsname(int master);
int grantpt(int master);
int unlockpt(int master);

#endif
