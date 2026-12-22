#include "core/kmem.h"

#include <string.h>

#include "core/arch.h"
#include "core/heap.h"
#include "core/kprintf.h"
#include "core/lock.h"
#include "core/memmap.h"

// The heap begins where the kernel's data ends.
extern char __end__;

static struct heap kheap;

void kmem_init(void)
{
    heap_init(&kheap, &__end__, kernel_heap_end - (uintptr_t)&__end__);
}

void *kmalloc(size_t size)
{
    if (in_interrupt())
        kpanic("kmalloc in an interrupt handler");
    preempt_disable();
    void *p = heap_alloc(&kheap, size);
    preempt_enable();
    return p;
}

void *kzalloc(size_t size)
{
    void *p = kmalloc(size);

    if (p)
        memset(p, 0, size);
    return p;
}

void kfree(void *p)
{
    if (in_interrupt())
        kpanic("kfree in an interrupt handler");
    preempt_disable();
    int bad = heap_free(&kheap, p);
    preempt_enable();
    if (bad)
        kpanic("kfree of %p, which is not an allocated block", p);
}

size_t kmem_total(void)
{
    return kheap.size;
}

size_t kmem_free(void)
{
    return kheap.free_bytes;
}
