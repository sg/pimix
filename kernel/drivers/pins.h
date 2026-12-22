#ifndef PIMIX_DRIVERS_PINS_H
#define PIMIX_DRIVERS_PINS_H

#include "board.h"

// Which driver has each of the chip's pins. Most are wired to something on the PicoCalc and
// belong to that for good; those on the header go to whichever driver asks first.

#define PIN_COUNT BOARD_PINS

// Sets down what the PicoCalc's own wiring gives away, and adds /proc/pins.
void pins_init(void);
// Gives the pin to the owner, who may have it already; -EBUSY if another has it.
int pin_claim(unsigned pin, const char *owner);
// Gives several, or none of them if any one is taken.
int pins_claim(const unsigned char *pins, unsigned count, const char *owner);
void pin_release(unsigned pin, const char *owner);
void pins_release(const unsigned char *pins, unsigned count, const char *owner);
// The owner's name, or NULL for a pin that is free.
const char *pin_owner(unsigned pin);

#endif
