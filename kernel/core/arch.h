#ifndef PIMIX_CORE_ARCH_H
#define PIMIX_CORE_ARCH_H

#include <stdint.h>

#ifdef PIMIX_HOST_TEST

// Host tests run one thread and no interrupts, so there is nothing to hold off.
static inline uint32_t irq_save(void) { return 0; }
static inline void irq_restore(uint32_t state) { (void)state; }

#else

#include "hardware/structs/m33.h"
#include "hardware/sync.h"
#include "pico/platform.h"

// Interrupts are held off with PRIMASK, and irq_restore() puts back whatever irq_save() found,
// so the pair nests.
static inline uint32_t irq_save(void)
{
    return save_and_disable_interrupts();
}

static inline void irq_restore(uint32_t state)
{
    restore_interrupts(state);
}

static inline int in_interrupt(void)
{
    return __get_current_exception() != 0;
}

// Asks for a context switch, which happens as soon as no interrupt handler is running and
// interrupts are enabled.
static inline void arch_pend_switch(void)
{
    m33_hw->icsr = M33_ICSR_PENDSVSET_BITS;
}

#endif

#endif
