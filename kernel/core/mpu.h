#ifndef PIMIX_CORE_MPU_H
#define PIMIX_CORE_MPU_H

#include <stdint.h>

// A piece of memory, in whole pages; a size of 0 is no memory at all.
struct mem_span {
    uint32_t base;
    uint32_t size;
};

// Closes everything to programs except flash, which they may read and run. The kernel keeps
// its access to all of memory.
void mpu_init(void);

// Opens two pieces of the pool to programs and closes the rest of it: the first to read and
// write, the second to read and run. Called with interrupts off, for the task about to run.
void mpu_user(const struct mem_span span[2]);

#endif
