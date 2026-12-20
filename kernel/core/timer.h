#ifndef PIMIX_CORE_TIMER_H
#define PIMIX_CORE_TIMER_H

#include <stdint.h>

#include "core/list.h"

// A function to be called once, from the tick interrupt with interrupts disabled, a number of
// ticks from now; it should do little more than wake a task, and may start its own timer again.
struct ktimer {
    struct list link;
    uint32_t expires;
    void (*fn)(void *);
    void *arg;
};

void ktimer_init(struct ktimer *t, void (*fn)(void *), void *arg);
// Starting a timer that is already waiting moves it; ticks must be below 2^31.
void ktimer_start(struct ktimer *t, uint32_t ticks);
void ktimer_cancel(struct ktimer *t);
int ktimer_pending(const struct ktimer *t);

// Called on every tick with the new tick count.
void ktimer_tick(uint32_t now);

#endif
