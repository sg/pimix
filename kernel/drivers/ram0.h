#ifndef PIMIX_DRIVERS_RAM0_H
#define PIMIX_DRIVERS_RAM0_H

// Adds /dev/ram0: the 8 MB of PSRAM on the PicoCalc's mainboard, as a block device.
int ram0_init(void);

#endif
