#ifndef PIMIX_DRIVERS_PWMDEV_H
#define PIMIX_DRIVERS_PWMDEV_H

// Adds /dev/pwm/N for the pins of the header, each a square wave when it is told to be.
int pwm_dev_init(void);

#endif
