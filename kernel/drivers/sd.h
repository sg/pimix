#ifndef PIMIX_DRIVERS_SD_H
#define PIMIX_DRIVERS_SD_H

// Makes the SD card /dev/sd0 and its partitions /dev/sd0p1 to /dev/sd0p4, and starts the
// task that notices a card being put in or taken out.
int sd_init(void);

#endif
