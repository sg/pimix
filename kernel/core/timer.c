#include "core/timer.h"

#include "core/arch.h"

// Sorted by time left, soonest first.
static struct list timers = { &timers, &timers };
static uint32_t now;

void ktimer_init(struct ktimer *t, void (*fn)(void *), void *arg)
{
    list_init(&t->link);
    t->fn = fn;
    t->arg = arg;
}

void ktimer_start(struct ktimer *t, uint32_t ticks)
{
    uint32_t state = irq_save();
    struct list *pos;

    list_del(&t->link);
    t->expires = now + ticks;
    // comparing time left, not expiry times, keeps the order right when the tick count wraps
    for (pos = timers.next; pos != &timers; pos = pos->next)
        if (list_entry(pos, struct ktimer, link)->expires - now > ticks)
            break;
    list_add_tail(pos, &t->link);
    irq_restore(state);
}

void ktimer_cancel(struct ktimer *t)
{
    uint32_t state = irq_save();

    list_del(&t->link);
    irq_restore(state);
}

int ktimer_pending(const struct ktimer *t)
{
    return !list_empty(&t->link);
}

void ktimer_tick(uint32_t ticks_now)
{
    uint32_t state = irq_save();

    now = ticks_now;
    while (!list_empty(&timers)) {
        struct ktimer *t = list_entry(timers.next, struct ktimer, link);

        if ((int32_t)(now - t->expires) < 0)
            break;
        // taken off the list first so that the function can start the timer again
        list_del(&t->link);
        t->fn(t->arg);
    }
    irq_restore(state);
}
