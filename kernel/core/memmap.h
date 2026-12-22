#ifndef PIMIX_CORE_MEMMAP_H
#define PIMIX_CORE_MEMMAP_H

#include <stdint.h>

// The pool: the memory that programs, files kept in memory and the block cache are given
// theirs from. It is the board's PSRAM if it has any, or else the top of SRAM.
extern uint32_t pool_base, pool_size;
// where the kernel's own heap ends
extern uint32_t kernel_heap_end;

// To be called once, before the first task is created: the SDK asks the boot ROM how much
// PSRAM there is, and the ROM's functions check their own progress with a counter in the
// processor that is not saved when tasks are switched, so two tasks in the ROM at once stop
// the system with an NMI. Nothing may call into the ROM once tasks are running.
void memmap_init(void);

#endif
