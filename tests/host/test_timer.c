#include <stdint.h>

#include "check.h"
#include "core/timer.h"

static char order[64];
static unsigned fired;
static struct ktimer again;
static unsigned again_left;

static void note(void *arg)
{
    if (fired < sizeof order - 1)
        order[fired++] = *(const char *)arg;
}

static void restart(void *arg)
{
    note(arg);
    if (--again_left)
        ktimer_start(&again, 2);
}

static int fired_is(const char *expected)
{
    order[fired] = 0;
    for (unsigned i = 0;; i++) {
        if (order[i] != expected[i])
            return 0;
        if (!order[i])
            return 1;
    }
}

// The whole test is run from several starting tick counts, one of them just before the
// count wraps round to zero.
static void run(uint32_t now)
{
    struct ktimer a, b, c, d;

    fired = 0;
    ktimer_tick(now);
    ktimer_init(&a, note, "a");
    ktimer_init(&b, note, "b");
    ktimer_init(&c, note, "c");
    ktimer_init(&d, note, "d");
    CHECK(!ktimer_pending(&a));
    ktimer_cancel(&a);

    // started out of order, fired in order of time, and in order of starting when equal
    ktimer_start(&c, 5);
    ktimer_start(&a, 2);
    ktimer_start(&d, 5);
    ktimer_start(&b, 3);
    CHECK(ktimer_pending(&a) && ktimer_pending(&d));
    ktimer_tick(++now);
    CHECK(fired_is(""));
    ktimer_tick(++now);
    CHECK(fired_is("a") && !ktimer_pending(&a));
    ktimer_tick(++now);
    CHECK(fired_is("ab"));
    ktimer_tick(++now);
    ktimer_tick(++now);
    CHECK(fired_is("abcd"));
    ktimer_tick(++now);
    CHECK(fired_is("abcd"));

    // a cancelled timer does not fire, and starting a waiting timer again moves it
    fired = 0;
    ktimer_start(&a, 1);
    ktimer_start(&b, 2);
    ktimer_start(&c, 3);
    ktimer_cancel(&b);
    ktimer_start(&a, 4);
    for (int i = 0; i < 5; i++)
        ktimer_tick(++now);
    CHECK(fired_is("ca"));

    // several ticks arriving as one run everything that came due in between
    fired = 0;
    ktimer_start(&a, 1);
    ktimer_start(&b, 2);
    ktimer_start(&c, 9);
    now += 3;
    ktimer_tick(now);
    CHECK(fired_is("ab") && ktimer_pending(&c));
    ktimer_cancel(&c);

    // a timer may start itself again from its own function
    fired = 0;
    again_left = 3;
    ktimer_init(&again, restart, "r");
    ktimer_start(&again, 2);
    ktimer_start(&a, 3);
    for (int i = 0; i < 8; i++)
        ktimer_tick(++now);
    CHECK(fired_is("rarr") && !ktimer_pending(&again));
}

int main(void)
{
    run(0);
    run(1000);
    run(0x7ffffffau);
    run(0xfffffff8u);
    return check_result("timer");
}
