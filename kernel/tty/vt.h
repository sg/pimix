#ifndef PIMIX_TTY_VT_H
#define PIMIX_TTY_VT_H

#include <stddef.h>
#include <stdint.h>

#include "tty/tty.h"

// The PicoCalc's own screen and keyboard as terminals: /dev/tty0 to /dev/tty3, of which one
// at a time is on the screen and has the keyboard. Each takes the escape sequences of a
// VT100 and of the Linux console that programs commonly send, in sixteen colours.

#define VT_COUNT 4

// Starts the task that draws the screen and makes the four devices.
int vt_init(void);
struct tty *vt_tty(unsigned n);
// Types bytes at the terminal that is on the screen.
void vt_key(const char *bytes, size_t n);
// Puts another terminal on the screen.
void vt_switch(unsigned n);
// Moves what the screen shows of its terminal back through the lines that have left the top,
// or forward again. vt_key() goes to the bottom before it types.
enum vt_scroll { VT_LINE_UP, VT_LINE_DOWN, VT_PAGE_UP, VT_PAGE_DOWN, VT_OLDEST, VT_BOTTOM };
void vt_scroll(enum vt_scroll how);
// Whether the screen shows anything other than the bottom.
int vt_scrolled_back(void);
// For the frame buffer's device. The first takes the screen from the terminals and clears
// it, or gives it back to them, and the second draws whole rows of pixels while the
// terminals do not have it. Both wait for the task that draws to have done it.
int vt_pictures(int on);
void vt_draw_rows(unsigned y, unsigned count, const uint16_t *pixels);
// Whether the program at the terminal on the screen has asked for the cursor keys to send
// their other sequences (DECCKM).
int vt_application_keys(void);

#endif
