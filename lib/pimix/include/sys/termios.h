#ifndef PIMIX_OVERLAY_SYS_TERMIOS_H
#define PIMIX_OVERLAY_SYS_TERMIOS_H

#include_next <sys/termios.h>

// not in POSIX, which is why picolibc's header leaves it out, but in every system's library
void cfmakeraw(struct termios *);

#endif
