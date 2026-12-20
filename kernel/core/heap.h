#ifndef PIMIX_CORE_HEAP_H
#define PIMIX_CORE_HEAP_H

#include <stddef.h>

struct heap_free;

// A first-fit allocator over one region of memory, with no locking of its own.
struct heap {
    struct heap_free *free;
    size_t size;
    size_t free_bytes;
};

void heap_init(struct heap *h, void *base, size_t size);
void *heap_alloc(struct heap *h, size_t size);
// Returns -1, and frees nothing, if p is not a block that is currently allocated.
int heap_free(struct heap *h, void *p);

// Walks the free list and returns 0 if it is sorted, within the region, fully merged and
// adds up to free_bytes.
int heap_check(const struct heap *h);

#endif
