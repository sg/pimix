#ifndef PIMIX_CORE_KMEM_H
#define PIMIX_CORE_KMEM_H

#include <stddef.h>

// The kernel's own heap, in SRAM, for use by tasks only and not by interrupt handlers.
void kmem_init(void);
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void kfree(void *p);

size_t kmem_total(void);
size_t kmem_free(void);

#endif
