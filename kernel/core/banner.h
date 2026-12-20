#ifndef PIMIX_CORE_BANNER_H
#define PIMIX_CORE_BANNER_H

// Prints "Pimix", name, the version and what the kernel found of the processor, flash and
// PSRAM, and panics if there is no PSRAM.
void banner_print(const char *name);

#endif
