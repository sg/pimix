#include "core/uaccess.h"

#include <errno.h>
#include <stdint.h>

#include "core/memmap.h"
#include "core/sched.h"
#include "pico.h"

static int inside(uintptr_t addr, size_t n, uintptr_t start, size_t size)
{
    return addr >= start && addr - start <= size && n <= size - (addr - start);
}

// A program can give the kernel only addresses it could use itself, or the kernel would read
// and write other processes' memory for it.
int user_writable(const void *p, size_t n)
{
    const struct mem_span *data = &current_task->user_mem[0];

    return inside((uintptr_t)p, n, data->base, data->size);
}

int user_readable(const void *p, size_t n)
{
    const struct mem_span *text = &current_task->user_mem[1];

    return user_writable(p, n) || inside((uintptr_t)p, n, text->base, text->size) ||
           inside((uintptr_t)p, n, XIP_BASE, PICO_FLASH_SIZE_BYTES);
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
