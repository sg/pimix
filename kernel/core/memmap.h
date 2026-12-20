#ifndef PIMIX_CORE_MEMMAP_H
#define PIMIX_CORE_MEMMAP_H

#include <stdint.h>

// The board's PSRAM is on the second chip select of the flash interface, which puts it 16 MB
// above the start of flash.
#define PSRAM_BASE 0x11000000u

// How much PSRAM there is, in bytes. The SDK's psram_get_size() asks the boot ROM each time,
// and the ROM's functions check their own progress with a counter in the processor that is
// not saved when tasks are switched, so two tasks in the ROM at once stop the system with an
// NMI: nothing may call into the ROM once tasks are running.
extern uint32_t psram_size;

// To be called once, before the first task is created.
void memmap_init(void);

#endif
