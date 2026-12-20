#ifndef PIMIX_CORE_MPU_H
#define PIMIX_CORE_MPU_H

// Closes everything to programs except flash, which they may read and run, and PSRAM, which
// they may read, write and run. The kernel keeps its access to all of memory.
void mpu_init(void);

#endif
