#ifndef PIMIX_CORE_MEMMAP_H
#define PIMIX_CORE_MEMMAP_H

// The board's PSRAM is on the second chip select of the flash interface, which puts it 16 MB
// above the start of flash.
#define PSRAM_BASE 0x11000000u

#endif
