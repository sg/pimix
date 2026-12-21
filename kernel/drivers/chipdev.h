#ifndef PIMIX_DRIVERS_CHIPDEV_H
#define PIMIX_DRIVERS_CHIPDEV_H

// Adds the chip's small devices: /dev/random and /dev/urandom, /dev/rtc and /dev/watchdog.
int chipdev_init(void);

#endif
