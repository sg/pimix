#include "core/irq.h"

#include <errno.h>
#include <stddef.h>

#include "core/arch.h"
#include "hardware/irq.h"

static struct {
    void (*handler)(void *);
    void *arg;
    const char *name;
    uint32_t count;
} slots[NUM_IRQS];

// The one function in the vector table for every attached interrupt, which finds out which
// interrupt it is running for so that the driver's handler can be given its argument.
static void irq_entry(void)
{
    unsigned irq = __get_current_exception() - VTABLE_FIRST_IRQ;

    slots[irq].count++;
    slots[irq].handler(slots[irq].arg);
}

int irq_attach(unsigned irq, void (*handler)(void *), void *arg, const char *name)
{
    if (irq >= NUM_IRQS || !handler)
        return -EINVAL;

    uint32_t state = irq_save();
    if (slots[irq].handler) {
        irq_restore(state);
        return -EBUSY;
    }
    slots[irq].handler = handler;
    slots[irq].arg = arg;
    slots[irq].name = name;
    irq_restore(state);

    irq_set_exclusive_handler(irq, irq_entry);
    irq_set_enabled(irq, true);
    return 0;
}

void irq_detach(unsigned irq)
{
    if (irq >= NUM_IRQS || !slots[irq].handler)
        return;
    irq_set_enabled(irq, false);
    irq_remove_handler(irq, irq_entry);
    slots[irq].handler = NULL;
    slots[irq].name = NULL;
}

uint32_t irq_count(unsigned irq)
{
    return irq < NUM_IRQS ? slots[irq].count : 0;
}

const char *irq_name(unsigned irq)
{
    return irq < NUM_IRQS ? slots[irq].name : NULL;
}
