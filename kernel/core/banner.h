#ifndef PIMIX_CORE_BANNER_H
#define PIMIX_CORE_BANNER_H

// Prints "Pimix", name, the version and what the kernel found of the processor, flash and
// memory, and panics if the board should have PSRAM and does not.
void banner_print(const char *name);

#endif
