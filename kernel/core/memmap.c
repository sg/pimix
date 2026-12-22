#include "core/memmap.h"

#include "board.h"
#include "core/pmem.h"

#if BOARD_PSRAM
#include "hardware/psram.h"

// It is on the second chip select of the flash interface, which puts it 16 MB above the start
// of flash.
#define PSRAM_BASE 0x11000000u
#endif

extern char __HeapLimit;

uint32_t pool_base, pool_size, kernel_heap_end;

void memmap_init(void)
{
    kernel_heap_end = (uint32_t)&__HeapLimit;
#if BOARD_PSRAM
    pool_base = PSRAM_BASE;
    pool_size = psram_get_size();
#else
    pool_size = BOARD_POOL_PAGES * PMEM_PAGE_SIZE;
    kernel_heap_end = pool_base = (kernel_heap_end - pool_size) & ~(PMEM_PAGE_SIZE - 1);
#endif
}
