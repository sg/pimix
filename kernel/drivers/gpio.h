#ifndef PIMIX_DRIVERS_GPIO_H
#define PIMIX_DRIVERS_GPIO_H

// Adds /dev/gpio/N for each pin of the PicoCalc's header that can be a plain input or output.
int gpio_dev_init(void);

#endif
