#include "core/kmem.h"

#include <string.h>

#include "core/arch.h"
#include "core/heap.h"
#include "core/kprintf.h"
#include "core/lock.h"

// The SDK's linker script leaves everything between the end of the kernel's data and the
// interrupt stack to the heap.
extern char __end__, __HeapLimit;

static struct heap kheap;

void kmem_init(void)
{
    heap_init(&kheap, &__end__, (size_t)(&__HeapLimit - &__end__));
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
