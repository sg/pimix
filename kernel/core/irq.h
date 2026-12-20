#ifndef PIMIX_CORE_IRQ_H
#define PIMIX_CORE_IRQ_H

#include <stdint.h>

// Enables a device interrupt and has handler(arg) called for it, in interrupt context; returns
// -EINVAL for a number that is not an interrupt and -EBUSY if the interrupt already has a
// handler.
int irq_attach(unsigned irq, void (*handler)(void *), void *arg, const char *name);
void irq_detach(unsigned irq);

// How many times the interrupt has been taken, and the name it was attached with or NULL.
uint32_t irq_count(unsigned irq);
const char *irq_name(unsigned irq);

#endif
