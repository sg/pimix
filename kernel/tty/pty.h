#ifndef PIMIX_TTY_PTY_H
#define PIMIX_TTY_PTY_H

// Pseudo terminals: /dev/ptmx, which gives each program that opens it one end of a new
// terminal, and /dev/pts/0 and so on, the other ends, which programs use as they do any
// terminal. What is written to one end is read at the other.
int pty_init(void);

#endif
