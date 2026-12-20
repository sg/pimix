#include "core/memmap.h"

#include "hardware/psram.h"

uint32_t psram_size;

void memmap_init(void)
{
    psram_size = psram_get_size();
}
