#ifndef PIMIX_DRIVERS_GPIO_H
#define PIMIX_DRIVERS_GPIO_H

// Adds /dev/gpio/N for each pin of the PicoCalc's header that can be a plain input or output.
int gpio_dev_init(void);

// The processor has one interrupt for all its pins. This has handler() called for it too, in
// interrupt context, for a driver whose pin is not one of the header's.
void gpio_other_pins(void (*handler)(void));

#endif
