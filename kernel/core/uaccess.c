#include "core/uaccess.h"

#include <errno.h>
#include <stdint.h>

#include "core/memmap.h"
#include "hardware/psram.h"
#include "pico/platform.h"

static int inside(uintptr_t addr, size_t n, uintptr_t start, size_t size)
{
    return addr >= start && addr - start <= size && n <= size - (addr - start);
}

int user_writable(const void *p, size_t n)
{
    return inside((uintptr_t)p, n, PSRAM_BASE, psram_get_size());
}

int user_readable(const void *p, size_t n)
{
    return user_writable(p, n) || inside((uintptr_t)p, n, XIP_BASE, PICO_FLASH_SIZE_BYTES);
}

long user_strnlen(const char *s, size_t max)
{
    for (size_t i = 0; i <= max; i++) {
        if (!user_readable(s + i, 1))
            return -EFAULT;
        if (!s[i])
            return (long)i;
    }
    return -ENAMETOOLONG;
}
