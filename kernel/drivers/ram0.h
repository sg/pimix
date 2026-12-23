#ifndef PIMIX_DRIVERS_RAM0_H
#define PIMIX_DRIVERS_RAM0_H

#include <stddef.h>
#include <stdint.h>

// Adds /dev/ram0: the 8 MB of PSRAM on the PicoCalc's mainboard, as a block device.
// Its last BOARD_RAM0_SYSTEM bytes are not part of the device, and are for the kernel's own use.
int ram0_init(void);

// Where the parts of that begin: the rows of the terminals (tty/rows.c) and the picture on the
// screen (tty/fb.c).
#define RAM0_ROWS    0u
#define RAM0_PICTURE (512u * 1024)

// Takes the chip, with its pins, until ram0_release().
int ram0_hold(void);
void ram0_release(void);
// Whether anything has the chip now: these, or an open or mounted /dev/ram0.
int ram0_running(void);
// Moves bytes to or from the kernel's part, at and n being multiples of 16. Any task may call
// these, and they fail while nothing has the chip.
int ram0_load(uint32_t at, void *buf, size_t n);
int ram0_store(uint32_t at, const void *buf, size_t n);

#endif
