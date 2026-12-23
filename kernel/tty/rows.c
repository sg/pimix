#include "tty/rows.h"

#include <string.h>

#include "board.h"
#include "core/pmem.h"
#include "drivers/ram0.h"
#include "tty/vt.h"

#if BOARD_PSRAM

static uint8_t *kept[VT_COUNT];

int rows_ready(unsigned n)
{
    // asked first so that the disk cache is not given up for this
    if (!kept[n] && pmem_largest_free() >= ROWS_KEPT * ROWS_BYTES / PMEM_PAGE_SIZE)
        kept[n] = pmem_alloc(ROWS_KEPT * ROWS_BYTES);
    return kept[n] != NULL;
}

int rows_there(void)
{
    return 1;
}

int rows_put(unsigned n, unsigned at, const void *row)
{
    memcpy(kept[n] + at * ROWS_BYTES, row, ROWS_BYTES);
    return 0;
}

const void *rows_get(unsigned n, unsigned at, void *buffer)
{
    (void)buffer;
    return kept[n] + at * ROWS_BYTES;
}

#else

_Static_assert(RAM0_ROWS + VT_COUNT * ROWS_KEPT * ROWS_BYTES <= RAM0_PICTURE, "the rows overlap the picture");

static uint32_t place(unsigned n, unsigned at)
{
    return RAM0_ROWS + (n * ROWS_KEPT + at) * ROWS_BYTES;
}

int rows_ready(unsigned n)
{
    (void)n;
    return ram0_running();
}

int rows_there(void)
{
    return ram0_running();
}

int rows_put(unsigned n, unsigned at, const void *row)
{
    return ram0_store(place(n, at), row, ROWS_BYTES);
}

const void *rows_get(unsigned n, unsigned at, void *buffer)
{
    return ram0_load(place(n, at), buffer, ROWS_BYTES) == 0 ? buffer : NULL;
}

#endif
