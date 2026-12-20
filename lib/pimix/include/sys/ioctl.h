#ifndef PIMIX_OVERLAY_SYS_IOCTL_H
#define PIMIX_OVERLAY_SYS_IOCTL_H

#include_next <sys/ioctl.h>

// struct winsize, which programs expect to come with the requests that take one
#include <sys/termios.h>

#endif
