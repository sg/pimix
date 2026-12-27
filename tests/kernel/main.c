// A firmware that runs the kernel core hard and reports on UART0 once a second until it is
// stopped; a line starting with FAIL, or a fault or panic that was not asked for, is a bug.
//
// A character received on UART0 makes a task called "victim" do something fatal, to show that
// it is reported: u undefined instruction, z division by zero, w write to an address with
// nothing there, o stack overflow, p panic; t lists the tasks.

#include <errno.h>
#include <string.h>

#include "core/arch.h"
#include "core/banner.h"
#include "core/fault.h"
#include "core/irq.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/memmap.h"
#include "core/pmem.h"
#include "core/sched.h"
#include "drivers/uart.h"
#include "hardware/timer.h"
#include "hardware/uart.h"

#define SPINNERS 3
#define LOCKERS  2
#define HOLDERS  2
#define RING     8
#define ALARM_US 3700

#define CHECK(cond, ...)             \
    do {                             \
        if (!(cond)) {               \
            failures++;              \
            kprintf("FAIL ");        \
            kprintf(__VA_ARGS__);    \
            kprintf("\n");           \
        }                            \
    } while (0)

unsigned regs_hold(uint32_t seed, const volatile uint32_t *counter, uint32_t change);

static volatile uint32_t failures;

// Tasks that never give up the processor, to show that it is taken from them in turn.
static volatile uint32_t spin_count[SPINNERS];

static void spinner(void *arg)
{
    volatile uint32_t *count = arg;

    for (;;)
        (*count)++;
}

// Two tasks add to one number under a mutex, in steps slow enough to be interrupted often.
static struct mutex lock = MUTEX_INIT(lock);
static volatile uint32_t locked_total, lock_count[LOCKERS];

static void locker(void *arg)
{
    volatile uint32_t *mine = arg;

    for (;;) {
        mutex_lock(&lock);
        uint32_t total = locked_total;
        for (volatile int i = 0; i < 200; i++)
            ;
        locked_total = total + 1;
        (*mine)++;
        mutex_unlock(&lock);
    }
}

static volatile uint32_t sleep_count, sleep_longest;

static void sleeper(void *arg)
{
    (void)arg;
    for (;;) {
        uint64_t start = time_us_64();
        ksleep_ms(10);
        uint32_t took = (uint32_t)(time_us_64() - start);

        CHECK(took >= 9900, "a sleep of 10 ms returned after %lu us", (unsigned long)took);
        CHECK(took < 60000, "a sleep of 10 ms took %lu us", (unsigned long)took);
        if (took > sleep_longest)
            sleep_longest = took;
        sleep_count++;
    }
}

// Numbers passed in order through a small buffer, with each side sleeping when it cannot go on.
static uint32_t ring[RING];
static unsigned ring_first, ring_used;
static struct waitq ring_not_empty = WAITQ_INIT(ring_not_empty), ring_not_full = WAITQ_INIT(ring_not_full);
static volatile uint32_t consumed;

static void producer(void *arg)
{
    (void)arg;
    for (uint32_t n = 0;; n++) {
        uint32_t state = irq_save();

        while (ring_used == RING)
            waitq_sleep(&ring_not_full, 0);
        ring[(ring_first + ring_used++) % RING] = n;
        waitq_wake_one(&ring_not_empty);
        irq_restore(state);
        // without a pause this pair would never let a task of lower priority run
        if (n % 64 == 63)
            ksleep_ticks(1);
    }
}

static void consumer(void *arg)
{
    (void)arg;
    for (uint32_t expected = 0;; expected++) {
        uint32_t state = irq_save();

        while (ring_used == 0)
            waitq_sleep(&ring_not_empty, 0);
        uint32_t n = ring[ring_first];
        ring_first = (ring_first + 1) % RING;
        ring_used--;
        waitq_wake_one(&ring_not_full);
        irq_restore(state);

        CHECK(n == expected, "the buffer gave %lu where %lu was due", (unsigned long)n, (unsigned long)expected);
        consumed++;
    }
}

// A hardware alarm whose interrupt handler wakes a task of the highest priority.
static struct waitq alarm_wq = WAITQ_INIT(alarm_wq);
static volatile uint32_t alarm_fired, alarm_waiting, alarm_handled, alarm_time, alarm_slowest;

static void alarm_interrupt(void *arg)
{
    volatile uint32_t *fired = arg;

    timer_hw->intr = 1u;
    timer_hw->alarm[0] = timer_hw->timerawl + ALARM_US;
    (*fired)++;
    if (!alarm_waiting++)
        alarm_time = timer_hw->timerawl;
    waitq_wake_one(&alarm_wq);
}

static void alarm_task(void *arg)
{
    (void)arg;
    CHECK(irq_attach(TIMER0_IRQ_0, alarm_interrupt, (void *)&alarm_fired, "test alarm") == 0, "irq_attach failed");
    CHECK(irq_attach(TIMER0_IRQ_0, alarm_interrupt, NULL, "twice") == -EBUSY, "an interrupt was attached twice");
    hw_set_bits(&timer_hw->inte, 1u);
    timer_hw->alarm[0] = timer_hw->timerawl + ALARM_US;

    for (;;) {
        uint32_t state = irq_save();

        while (!alarm_waiting)
            if (waitq_sleep(&alarm_wq, HZ) != 0 && !alarm_waiting)
                CHECK(0, "no alarm interrupt for a second");
        uint32_t count = alarm_waiting, late = timer_hw->timerawl - alarm_time;
        alarm_waiting = 0;
        irq_restore(state);

        alarm_handled += count;
        if (late > alarm_slowest)
            alarm_slowest = late;
    }
}

// A timer that starts itself again on every tick.
static struct ktimer tick_timer;
static volatile uint32_t every_tick;

static void count_tick(void *arg)
{
    (void)arg;
    every_tick++;
    ktimer_start(&tick_timer, 1);
}

static volatile uint32_t hold_count[HOLDERS];

static void holder(void *arg)
{
    unsigned which = (unsigned)(uintptr_t)arg;

    for (uint32_t round = 0;; round++) {
        unsigned changed = regs_hold(0x10000u * (which + 1) + round * 64, &every_tick, 3);

        CHECK(changed == 0, "%u registers of holder %u changed while it waited", changed, which);
        hold_count[which]++;
    }
}

// Tasks made and ended over and over, and pages of the pool taken, written, read back and returned.
static struct waitq child_wq = WAITQ_INIT(child_wq);
static volatile uint32_t child_ran, churn_count;

static void child(void *arg)
{
    uint32_t state = irq_save();

    child_ran = (uint32_t)(uintptr_t)arg;
    waitq_wake_all(&child_wq);
    irq_restore(state);
}

static void churn(void *arg)
{
    size_t pages = pmem_free_pages();
    const size_t words = 3 * PMEM_PAGE_SIZE / sizeof(uint32_t);

    (void)arg;
    for (uint32_t n = 1;; n++) {
        CHECK(kthread_create("child", child, (void *)(uintptr_t)n, PRIO_USER, 1024) != NULL, "kthread_create failed");
        uint32_t state = irq_save();
        while (child_ran != n)
            if (waitq_sleep(&child_wq, HZ) != 0)
                break;
        irq_restore(state);
        CHECK(child_ran == n, "child %lu did not run", (unsigned long)n);

        uint32_t *block = pmem_alloc(words * sizeof *block);
        CHECK(block != NULL, "pmem_alloc failed");
        if (block) {
            unsigned wrong = 0;

            for (size_t i = 0; i < words; i++)
                block[i] = n * 2654435761u + i;
            ksleep_ticks(2);
            for (size_t i = 0; i < words; i++)
                wrong += block[i] != n * 2654435761u + i;
            CHECK(wrong == 0, "%u words of the pool changed", wrong);
            pmem_free(block);
        }
        CHECK(pmem_free_pages() == pages, "pages of the pool were lost");
        churn_count++;
    }
}

// A task of low priority holds a mutex while a task of middle priority keeps the processor
// busy, so this task of higher priority gets the mutex promptly only if the holder is lent its
// priority.
static struct mutex lent = MUTEX_INIT(lent);
static struct waitq lent_wq = WAITQ_INIT(lent_wq);
static volatile uint32_t lent_held, lent_done, lent_count, lent_slowest;

static void busy_for(uint32_t us)
{
    uint64_t end = time_us_64() + us;

    while (time_us_64() < end)
        ;
}

static void low_holder(void *arg)
{
    (void)arg;
    mutex_lock(&lent);
    uint32_t state = irq_save();
    lent_held = 1;
    waitq_wake_all(&lent_wq);
    irq_restore(state);
    busy_for(20000);
    mutex_unlock(&lent);
}

static void middle_hog(void *arg)
{
    uint64_t end = time_us_64() + 400000;

    (void)arg;
    while (!lent_done && time_us_64() < end)
        ;
}

static void inversion(void *arg)
{
    (void)arg;
    for (;;) {
        ksleep_ms(1500);
        lent_held = lent_done = 0;
        kthread_create("low", low_holder, NULL, PRIO_LOW, 1024);
        uint32_t state = irq_save();
        while (!lent_held)
            waitq_sleep(&lent_wq, 0);
        irq_restore(state);
        kthread_create("middle", middle_hog, NULL, PRIO_USER, 1024);

        uint64_t start = time_us_64();
        mutex_lock(&lent);
        uint32_t waited = (uint32_t)(time_us_64() - start);
        lent_done = 1;
        mutex_unlock(&lent);

        CHECK(waited < 100000, "a mutex held at low priority took %lu us to get", (unsigned long)waited);
        if (waited > lent_slowest)
            lent_slowest = waited;
        lent_count++;
    }
}

// The processor settings the kernel depends on, read back once the scheduler has set them.
static void check_processor(void)
{
    uint32_t wanted = M33_SHCSR_MEMFAULTENA_BITS | M33_SHCSR_BUSFAULTENA_BITS | M33_SHCSR_USGFAULTENA_BITS;
    uint32_t priorities = m33_hw->shpr[2], lowest;

    CHECK((m33_hw->shcsr & wanted) == wanted, "the fault exceptions are not enabled: shcsr %08lx",
          (unsigned long)m33_hw->shcsr);
    CHECK(m33_hw->ccr & M33_CCR_DIV_0_TRP_BITS, "division by zero does not trap");

    // an interrupt priority register holds only the bits the processor implements
    m33_hw->shpr[1] |= 0xffu << 24;
    lowest = m33_hw->shpr[1] >> 24;
    m33_hw->shpr[1] &= ~(0xffu << 24);
    CHECK(lowest && (priorities >> 16 & 0xff) == lowest && priorities >> 24 == lowest,
          "the context switch and the tick are not at the lowest priority: shpr3 %08lx",
          (unsigned long)priorities);
}

struct progress {
    const char *what;
    volatile uint32_t *count;
    uint32_t last;
};

// Once a second, checks that every task above has moved on and that the numbers still agree.
static void supervisor(void *arg)
{
    static struct progress progress[] = {
        { "spinner 0", &spin_count[0], 0 }, { "spinner 1", &spin_count[1], 0 }, { "spinner 2", &spin_count[2], 0 },
        { "locker 0", &lock_count[0], 0 },  { "locker 1", &lock_count[1], 0 },  { "sleeper", &sleep_count, 0 },
        { "consumer", &consumed, 0 },       { "alarm", &alarm_handled, 0 },     { "holder 0", &hold_count[0], 0 },
        { "holder 1", &hold_count[1], 0 },  { "churn", &churn_count, 0 },       { "tick timer", &every_tick, 0 },
    };
    size_t heap_at_start = kmem_free();
    uint32_t start = sched_ticks(), timer_start = every_tick;
    uint32_t spin_last[SPINNERS] = { 0 };

    (void)arg;
    check_processor();
    for (uint32_t second = 1;; second++) {
        ksleep_ticks(start + second * HZ - sched_ticks());

        for (unsigned i = 0; i < count_of(progress); i++) {
            uint32_t now = *progress[i].count;

            CHECK(now != progress[i].last, "%s made no progress in a second", progress[i].what);
            progress[i].last = now;
        }

        mutex_lock(&lock);
        CHECK(locked_total == lock_count[0] + lock_count[1], "the mutex let two tasks in at once");
        mutex_unlock(&lock);

        uint32_t state = irq_save();
        uint32_t fired = alarm_fired, waiting = alarm_waiting, handled = alarm_handled;
        uint32_t counted = irq_count(TIMER0_IRQ_0), ticks = sched_ticks() - start, timed = every_tick - timer_start;
        irq_restore(state);
        CHECK(handled + waiting == fired, "alarm interrupts were lost: %lu taken, %lu handled", (unsigned long)fired,
              (unsigned long)handled);
        CHECK(counted == fired, "irq_count gives %lu for %lu interrupts", (unsigned long)counted, (unsigned long)fired);
        CHECK(alarm_slowest < 20000, "an alarm waited %lu us for its task", (unsigned long)alarm_slowest);
        CHECK(timed + 1 >= ticks && timed <= ticks + 1, "the tick timer ran %lu times in %lu ticks",
              (unsigned long)timed, (unsigned long)ticks);

        // tasks that have ended keep their stacks until the next one is made
        CHECK(kmem_free() + 8192 >= heap_at_start, "the kernel heap is leaking: %u bytes free, %u at the start",
              (unsigned)kmem_free(), (unsigned)heap_at_start);

        // the counts wrap round every twenty minutes or so, which the differences survive
        uint32_t least = UINT32_MAX, most = 0;

        for (unsigned i = 0; i < SPINNERS; i++) {
            uint32_t now = spin_count[i], done = now - spin_last[i];

            spin_last[i] = now;
            least = done < least ? done : least;
            most = done > most ? done : most;
        }
        CHECK(second < 10 || most / 2 < least, "the spinners did not get equal turns in a second: %lu and %lu",
              (unsigned long)least, (unsigned long)most);

        kprintf("soak: %lu s, %lu failures, %lu switches\n", (unsigned long)second, (unsigned long)failures,
                (unsigned long)sched_switches());
        kprintf("  spin %lu %lu %lu, lock %lu+%lu, sleep %lu (longest %lu us), buffer %lu, alarm %lu (slowest %lu us),"
                " hold %lu+%lu, churn %lu, lent %lu (slowest %lu us), heap %u\n",
                (unsigned long)spin_count[0], (unsigned long)spin_count[1], (unsigned long)spin_count[2],
                (unsigned long)lock_count[0], (unsigned long)lock_count[1], (unsigned long)sleep_count,
                (unsigned long)sleep_longest, (unsigned long)consumed, (unsigned long)handled,
                (unsigned long)alarm_slowest, (unsigned long)hold_count[0], (unsigned long)hold_count[1],
                (unsigned long)churn_count, (unsigned long)lent_count, (unsigned long)lent_slowest,
                (unsigned)kmem_free());
    }
}

static void undefined_instruction(void *arg)
{
    (void)arg;
    __asm volatile("udf #0");
}

static void divide_by_zero(void *arg)
{
    // both are volatile so that the compiler has to use the divide instruction
    volatile int number = 1000, zero = 0;

    (void)arg;
    kprintf("%d\n", number / zero);
}

static void wild_write(void *arg)
{
    (void)arg;
    *(volatile uint32_t *)0x30000000 = 1;
}

static __attribute__((noinline)) unsigned recurse(unsigned depth)
{
    volatile char pad[200];

    // every byte is written so that no part of the stack is stepped over untouched
    for (unsigned i = 0; i < sizeof pad; i++)
        pad[i] = (char)depth;
    if (depth)
        pad[1] = (char)recurse(depth - 1);
    return pad[0] + pad[1];
}

static void overflow(void *arg)
{
    (void)arg;
    // about 2.6 KB of a 2 KB stack, which the processor's stack limit stops on the board and
    // the check made at the next switch finds in the simulator, which has no stack limit
    recurse(11);
    sched_yield();
    kprintf("FAIL the stack overflow was not noticed\n");
}

static void ask_for_panic(void *arg)
{
    (void)arg;
    kpanic("asked for by the test");
}

static void commands(void *arg)
{
    (void)arg;
    for (;;) {
        ksleep_ms(20);
        while (uart_is_readable(uart0)) {
            void (*fatal)(void *) = NULL;

            switch (uart_getc(uart0)) {
            case 'u': fatal = undefined_instruction; break;
            case 'z': fatal = divide_by_zero; break;
            case 'w': fatal = wild_write; break;
            case 'o': fatal = overflow; break;
            case 'p': fatal = ask_for_panic; break;
            case 't': sched_dump(); break;
            }
            // this block, which is never freed, is what the overflow runs into where nothing
            // stops it at the end of the stack
            if (fatal == overflow)
                (void)kmalloc(2048);
            if (fatal)
                kthread_create("victim", fatal, NULL, PRIO_KERNEL, 2048);
        }
    }
}

// Checks that need no other task, made before the scheduler starts.
static void first_checks(void)
{
    static char text[KLOG_SIZE];
    uint32_t pos = 0;
    size_t n = klog_read(&pos, text, sizeof text - 1);

    text[n] = 0;
    CHECK(strstr(text, "Pimix kernel test") != NULL, "the log does not hold the first message");
    CHECK(klog_read(&pos, text, sizeof text) == 0, "the log gave the same bytes twice");

    uint32_t shown = 0, console = pos;

    klog_to_console(0);
    kprintf("logged ");
    kprintf_console("colour ");
    kprintf_alert("alert ");
    for (int i = 0; i < 3; i++)
        kprintf_failure(&shown, "failure%d ", i);
    klog_to_console(1);
    kprintf("both\n");
    text[klog_read(&pos, text, sizeof text - 1)] = 0;
    CHECK(!strcmp(text, "logged alert failure0 failure1 failure2 both\n"), "the log has \"%s\"", text);
    text[klog_console_read(&console, text, sizeof text - 1)] = 0;
    CHECK(!strcmp(text, "colour alert failure0 both\n"), "the console has \"%s\"", text);

    size_t free_before = kmem_free();
    char *a = kmalloc(100), *b = kzalloc(5000);
    CHECK(a && b && a != b, "kmalloc failed");
    CHECK(b && b[0] == 0 && b[4999] == 0, "kzalloc did not clear the block");
    kfree(a);
    kfree(b);
    CHECK(kmem_free() == free_before, "freeing did not give back what was allocated");

    size_t pages = pmem_free_pages();
    void *p = pmem_alloc(10 * PMEM_PAGE_SIZE), *q = pmem_alloc(1);
    CHECK(p && q && (uintptr_t)p >= pool_base && ((uintptr_t)p & (PMEM_PAGE_SIZE - 1)) == 0, "pmem_alloc failed");
    CHECK(pmem_free_pages() == pages - 11, "pmem_alloc took the wrong number of pages");
    pmem_free(p);
    pmem_free(q);
    CHECK(pmem_free_pages() == pages && pmem_largest_free() == pages, "pmem_free did not give the pages back");

    kprintf("first checks: %lu failures\n", (unsigned long)failures);
}

int main(void)
{
    memmap_init();
    uart_console_init();
    fault_init();
    banner_print("kernel test ");
    kmem_init();
    pmem_init(pool_base, pool_size);
    sched_init();
    first_checks();

    ktimer_init(&tick_timer, count_tick, NULL);
    ktimer_start(&tick_timer, 1);

    for (unsigned i = 0; i < SPINNERS; i++)
        kthread_create("spinner", spinner, (void *)&spin_count[i], PRIO_LOW, 1024);
    for (unsigned i = 0; i < LOCKERS; i++)
        kthread_create("locker", locker, (void *)&lock_count[i], PRIO_LOW, 1024);
    for (unsigned i = 0; i < HOLDERS; i++)
        kthread_create("holder", holder, (void *)(uintptr_t)i, PRIO_LOW, 2048);
    kthread_create("sleeper", sleeper, NULL, PRIO_USER, 2048);
    kthread_create("producer", producer, NULL, PRIO_USER, 2048);
    kthread_create("consumer", consumer, NULL, PRIO_USER, 2048);
    kthread_create("churn", churn, NULL, PRIO_USER, 2048);
    kthread_create("alarm", alarm_task, NULL, PRIO_HIGH, 2048);
    kthread_create("inversion", inversion, NULL, PRIO_KERNEL, 2048);
    kthread_create("supervisor", supervisor, NULL, PRIO_KERNEL, KSTACK_SIZE);
    kthread_create("commands", commands, NULL, PRIO_KERNEL, KSTACK_SIZE);

    sched_start();
}
