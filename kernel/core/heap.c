#include "core/heap.h"

#include <stdint.h>

// Free blocks are kept on a list sorted by address, which lets a block being freed be merged
// with its neighbours without any marker at the end of each block.
struct heap_free {
    size_t size;
    struct heap_free *next;
};

struct heap_used {
    size_t size;
    size_t magic;
};

#define UNIT       (2 * sizeof(void *))
#define USED_MAGIC ((size_t)0xa110c8ed)

_Static_assert(sizeof(struct heap_free) == UNIT && sizeof(struct heap_used) == UNIT, "heap header size");

void heap_init(struct heap *h, void *base, size_t size)
{
    uintptr_t start = ((uintptr_t)base + UNIT - 1) & ~(UNIT - 1);
    uintptr_t end = ((uintptr_t)base + size) & ~(UNIT - 1);

    h->free = (struct heap_free *)start;
    h->free->size = end - start;
    h->free->next = NULL;
    h->size = end - start;
    h->free_bytes = end - start;
}

void *heap_alloc(struct heap *h, size_t size)
{
    if (size == 0 || size > h->size)
        return NULL;
    size_t need = ((size + UNIT - 1) & ~(UNIT - 1)) + sizeof(struct heap_used);

    for (struct heap_free **link = &h->free; *link; link = &(*link)->next) {
        struct heap_free *block = *link;

        if (block->size < need)
            continue;
        if (block->size - need >= 2 * UNIT) {
            struct heap_free *rest = (struct heap_free *)((char *)block + need);

            rest->size = block->size - need;
            rest->next = block->next;
            *link = rest;
        } else {
            // a remainder too small to hold a header and any data goes with the block
            need = block->size;
            *link = block->next;
        }
        struct heap_used *used = (struct heap_used *)block;

        used->size = need;
        used->magic = USED_MAGIC;
        h->free_bytes -= need;
        return used + 1;
    }
    return NULL;
}

int heap_free(struct heap *h, void *p)
{
    if (!p)
        return 0;
    struct heap_used *used = (struct heap_used *)p - 1;

    // a wrong magic means a double free, a pointer that was never allocated, or an overrun
    // of the block before this one
    if (used->magic != USED_MAGIC)
        return -1;
    used->magic = 0;

    struct heap_free *block = (struct heap_free *)used;
    size_t size = used->size;
    struct heap_free *prev = NULL, *next = h->free;

    while (next && next < block) {
        prev = next;
        next = next->next;
    }
    block->size = size;
    block->next = next;
    if (prev)
        prev->next = block;
    else
        h->free = block;
    h->free_bytes += size;

    if (next && (char *)block + block->size == (char *)next) {
        block->size += next->size;
        block->next = next->next;
    }
    if (prev && (char *)prev + prev->size == (char *)block) {
        prev->size += block->size;
        prev->next = block->next;
    }
    return 0;
}

int heap_check(const struct heap *h)
{
    size_t total = 0;

    for (const struct heap_free *block = h->free; block; block = block->next) {
        if (block->size < UNIT || block->size % UNIT != 0)
            return -1;
        if (block->next && (const char *)block + block->size >= (const char *)block->next)
            return -2;
        total += block->size;
    }
    return total == h->free_bytes && total <= h->size ? 0 : -3;
}
