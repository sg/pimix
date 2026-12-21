#ifndef PIMIX_DRIVERS_CHIPDEV_H
#define PIMIX_DRIVERS_CHIPDEV_H

// Adds the small devices of the chip and its board: /dev/random and /dev/urandom, /dev/rtc,
// /dev/watchdog and /dev/button.
int chipdev_init(void);

#endif
