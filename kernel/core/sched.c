#include "core/sched.h"

#include <errno.h>
#include <string.h>

#include "core/arch.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/task_offsets.h"
#include "hardware/clocks.h"

#define SLICE_TICKS      2
#define IDLE_PRIORITY    TASK_PRIORITIES
#define IDLE_STACK_WORDS 256
// Every stack is filled with this when it is made, so that a changed word at its lowest address
// shows an overflow and the words still holding it show how much was never used.
#define STACK_FILL       0x5aa5c33cu
// thread mode, process stack, no floating-point state
#define EXC_RETURN_TASK  0xfffffffdu
#define XPSR_THUMB       0x01000000u

_Static_assert(offsetof(struct task, ctx) == 0, "switch.S finds the context at the start of the task");
_Static_assert(offsetof(struct context, psp) == 32 && offsetof(struct context, psplim) == 36 &&
               offsetof(struct context, control) == 40 && offsetof(struct context, exc_return) == 44 &&
               offsetof(struct context, s16_s31) == 48, "switch.S depends on this layout");
_Static_assert(offsetof(struct task, uregs) == TASK_UREGS && offsetof(struct uregs, psp) == 32 &&
               offsetof(struct uregs, exc_return) == 36 && offsetof(struct uregs, s16_s31) == 40 &&
               offsetof(struct task, kstack_top) == TASK_KSTACK_TOP &&
               offsetof(struct task, kstack_limit) == TASK_KSTACK_LIMIT &&
               offsetof(struct task, ustack_limit) == TASK_USTACK_LIMIT, "user_entry.S depends on this layout");
_Static_assert(offsetof(struct task, signal_due) == TASK_SIGNAL_DUE, "switch.S depends on this layout");

void sched_enter_idle(void *stack_top, void *stack_limit, void (*loop)(void)) __attribute__((noreturn));

static uint32_t idle_stack[IDLE_STACK_WORDS];

// The code that runs from reset is the idle task from the start, with preemption disabled so
// that tasks made during start-up do not run until sched_start().
static struct task idle_task = {
    .name = "idle",
    .priority = IDLE_PRIORITY,
    .base_priority = IDLE_PRIORITY,
    .state = TASK_READY,
    .preempt_count = 1,
    .stack = idle_stack,
    .stack_size = sizeof idle_stack,
    .link = { &idle_task.link, &idle_task.link },
    .timer = { .link = { &idle_task.timer.link, &idle_task.timer.link } },
};
__attribute__((weak)) void mpu_user(const struct mem_span span[2]);

struct task *current_task = &idle_task;

static struct list run_queue[TASK_PRIORITIES + 1];
static struct list all_tasks = { &all_tasks, &all_tasks };
static struct list dead_tasks = { &dead_tasks, &dead_tasks };
static volatile uint32_t tick_count;
static uint32_t switch_count;
static int next_id = 1;

static void fill_stack(struct task *t)
{
    uint32_t *word = t->stack;

    for (size_t i = 0; i < t->stack_size / sizeof *word; i++)
        word[i] = STACK_FILL;
}

// Interrupts must be disabled.
static void make_ready(struct task *t)
{
    list_del(&t->link);
    t->state = TASK_READY;
    list_add_tail(&run_queue[t->priority], &t->link);
    if (t->priority < current_task->priority)
        arch_pend_switch();
}

// Interrupts must be disabled.
static void set_priority(struct task *t, unsigned priority)
{
    if (t->priority == priority)
        return;
    t->priority = (uint8_t)priority;
    if (t->state == TASK_READY) {
        list_del(&t->link);
        list_add_tail(&run_queue[priority], &t->link);
        arch_pend_switch();
    }
}

static void sleep_timeout(void *arg)
{
    struct task *t = arg;

    if (t->state == TASK_SLEEPING) {
        t->timed_out = 1;
        make_ready(t);
    }
}

void preempt_disable(void)
{
    current_task->preempt_count++;
}

void preempt_enable(void)
{
    struct task *t = current_task;

    if (--t->preempt_count == 0 && t->need_resched) {
        t->need_resched = 0;
        arch_pend_switch();
    }
}

// Called by the context switch, with interrupts disabled, to choose the task to run next.
struct task *sched_pick(void)
{
    struct task *cur = current_task, *next = NULL;

    if (*(uint32_t *)cur->stack != STACK_FILL)
        kpanic("stack overflow in task %d (%s)", cur->id, cur->name);

    // a task that has disabled preemption keeps the processor unless it gives it up itself
    if (cur->state == TASK_READY && cur->preempt_count && !cur->yielding) {
        cur->need_resched = 1;
        return cur;
    }
    cur->yielding = 0;

    for (unsigned p = 0; p <= IDLE_PRIORITY; p++) {
        if (!list_empty(&run_queue[p])) {
            next = list_entry(run_queue[p].next, struct task, link);
            break;
        }
    }
    if (next != cur) {
        next->switches++;
        switch_count++;
        current_task = next;
        // firmware built without the process layer has no programs to confine
        if (mpu_user)
            mpu_user(next->user_mem);
    }
    return next;
}

void sched_switch_in_handler(void)
{
    kpanic("context switch inside an interrupt handler");
}

void isr_systick(void)
{
    uint32_t state = irq_save();
    struct task *t = current_task;

    tick_count++;
    t->run_ticks++;
    ktimer_tick(tick_count);

    if (t != &idle_task && t->state == TASK_READY && --t->slice == 0) {
        struct list *queue = &run_queue[t->priority];

        t->slice = SLICE_TICKS;
        // with nobody else waiting at this priority the task just carries on
        if (queue->next != queue->prev) {
            list_del(&t->link);
            list_add_tail(queue, &t->link);
            arch_pend_switch();
        }
    }
    irq_restore(state);
}

uint32_t sched_ticks(void)
{
    return tick_count;
}

uint32_t sched_switches(void)
{
    return switch_count;
}

static void reap(void)
{
    for (;;) {
        uint32_t state = irq_save();
        struct task *t = NULL;

        if (!list_empty(&dead_tasks)) {
            t = list_entry(dead_tasks.next, struct task, link);
            list_del(&t->link);
        }
        irq_restore(state);
        if (!t)
            return;
        kfree(t->stack);
        kfree(t);
    }
}

static void idle_loop(void)
{
    preempt_enable();
    for (;;) {
        reap();
        __wfi();
    }
}

void sched_init(void)
{
    for (unsigned p = 0; p <= IDLE_PRIORITY; p++)
        list_init(&run_queue[p]);
    fill_stack(&idle_task);
    ktimer_init(&idle_task.timer, sleep_timeout, &idle_task);
    list_add_tail(&run_queue[IDLE_PRIORITY], &idle_task.link);
    list_add_tail(&all_tasks, &idle_task.all);
}

void sched_start(void)
{
    // PendSV and the tick get the lowest priority there is, so that a context switch never
    // interrupts another handler; hw_set_bits() cannot do it, because the processor's own
    // registers have no set and clear aliases.
    m33_hw->shpr[2] |= 0xffu << 16 | 0xffu << 24;

    m33_hw->syst_rvr = clock_get_hz(clk_sys) / HZ - 1;
    m33_hw->syst_cvr = 0;
    m33_hw->syst_csr = M33_SYST_CSR_CLKSOURCE_BITS | M33_SYST_CSR_TICKINT_BITS | M33_SYST_CSR_ENABLE_BITS;

    sched_enter_idle(idle_stack + IDLE_STACK_WORDS, idle_stack, idle_loop);
}

struct task *kthread_create(const char *name, void (*fn)(void *), void *arg, unsigned priority,
                            size_t stack_size)
{
    if (priority >= TASK_PRIORITIES || stack_size < 256)
        return NULL;
    // the idle task may never get to run on a busy system, so the stacks of tasks that have
    // ended are also freed here
    reap();

    stack_size = (stack_size + 7) & ~(size_t)7;
    // the stack is allocated first so that the task structure is not what lies just below it
    void *stack = kmalloc(stack_size);
    struct task *t = kzalloc(sizeof *t);

    if (!stack || !t) {
        kfree(stack);
        kfree(t);
        return NULL;
    }
    t->name = name;
    t->priority = t->base_priority = (uint8_t)priority;
    t->slice = SLICE_TICKS;
    t->stack = stack;
    t->stack_size = stack_size;
    t->kstack_limit = (uint32_t)stack;
    t->kstack_top = (uint32_t)stack + stack_size;
    fill_stack(t);
    list_init(&t->link);
    ktimer_init(&t->timer, sleep_timeout, t);

    // the task starts by returning from the context switch, which takes these from its stack
    // as if an exception had interrupted it at the first instruction of fn
    uint32_t *frame = (uint32_t *)((char *)stack + stack_size) - 8;
    memset(frame, 0, 8 * sizeof *frame);
    frame[0] = (uint32_t)arg;
    frame[5] = (uint32_t)kthread_exit;
    frame[6] = (uint32_t)fn & ~1u;
    frame[7] = XPSR_THUMB;
    t->ctx.psp = (uint32_t)frame;
    t->ctx.psplim = (uint32_t)stack;
    t->ctx.exc_return = EXC_RETURN_TASK;

    uint32_t state = irq_save();
    t->id = next_id++;
    list_add_tail(&all_tasks, &t->all);
    make_ready(t);
    irq_restore(state);
    return t;
}

void kthread_exit(void)
{
    struct task *t = current_task;

    (void)irq_save();
    t->state = TASK_DEAD;
    list_del(&t->link);
    list_del(&t->all);
    list_add_tail(&dead_tasks, &t->link);
    arch_pend_switch();
    __asm volatile("cpsie i\n isb");
    for (;;)
        ;
}

void sched_yield(void)
{
    uint32_t state = irq_save();
    struct task *t = current_task;

    if (t != &idle_task) {
        list_del(&t->link);
        list_add_tail(&run_queue[t->priority], &t->link);
        t->slice = SLICE_TICKS;
        t->yielding = 1;
        arch_pend_switch();
    }
    irq_restore(state);
}

// With first set the task goes to the front of the queue, to be the next one woken.
static int sleep_on(struct waitq *q, uint32_t ticks, int first)
{
    struct task *t = current_task;

    if (t == &idle_task || in_interrupt())
        kpanic("sleep outside a task");

    t->state = TASK_SLEEPING;
    t->timed_out = 0;
    list_del(&t->link);
    list_add_tail(first ? q->tasks.next : &q->tasks, &t->link);
    if (ticks)
        ktimer_start(&t->timer, ticks);
    arch_pend_switch();

    __asm volatile("cpsie i\n isb");
    // the switch to another task happens here, and this task carries on once it is ready again
    while (t->state != TASK_READY)
        ;
    __asm volatile("cpsid i");

    ktimer_cancel(&t->timer);
    return t->timed_out ? -ETIMEDOUT : 0;
}

int waitq_sleep(struct waitq *q, uint32_t ticks)
{
    return sleep_on(q, ticks, 0);
}

int waitq_sleep_signal(struct waitq *q, uint32_t ticks)
{
    struct task *t = current_task;

    if (t->signal_due)
        return -EINTR;
    t->interruptible = 1;
    t->interrupted = 0;
    int result = sleep_on(q, ticks, 0);
    t->interruptible = 0;
    return t->interrupted ? -EINTR : result;
}

void task_signal(struct task *t)
{
    uint32_t state = irq_save();

    t->signal_due = 1;
    if (t->state == TASK_SLEEPING && t->interruptible) {
        t->interrupted = 1;
        make_ready(t);
    }
    irq_restore(state);
}

void waitq_wake_one(struct waitq *q)
{
    uint32_t state = irq_save();

    if (!list_empty(&q->tasks))
        make_ready(list_entry(q->tasks.next, struct task, link));
    irq_restore(state);
}

void waitq_wake_all(struct waitq *q)
{
    uint32_t state = irq_save();

    while (!list_empty(&q->tasks))
        make_ready(list_entry(q->tasks.next, struct task, link));
    irq_restore(state);
}

void ksleep_ticks(uint32_t ticks)
{
    // nothing is ever woken from this queue, so only the timeout ends the sleep
    static struct waitq nobody = WAITQ_INIT(nobody);
    uint32_t state = irq_save();

    waitq_sleep(&nobody, ticks ? ticks : 1);
    irq_restore(state);
}

void ksleep_ms(uint32_t ms)
{
    // one more tick, because the tick in progress may be nearly over
    ksleep_ticks(MS_TO_TICKS(ms) + 1);
}

// A released mutex is marked free, which lets its last holder take it again without a context
// switch, and is passed straight to a waiter only when that waiter has already woken once to
// find it taken, so that nobody waits for ever.
void mutex_lock(struct mutex *m)
{
    uint32_t state = irq_save();
    struct task *t = current_task;
    int woken = 0;

    if (m->owner == t)
        kpanic("mutex locked twice by task %d (%s)", t->id, t->name);
    while (m->owner && m->owner != t) {
        if (woken)
            m->handoff = 1;
        // The owner runs at the priority of its most urgent waiter until it lets go, or tasks
        // of a priority between the two could keep the waiter waiting for as long as they
        // liked.
        if (m->owner->priority > t->priority)
            set_priority(m->owner, t->priority);
        sleep_on(&m->waiters, 0, woken);
        woken = 1;
    }
    m->owner = t;
    irq_restore(state);
}

void mutex_unlock(struct mutex *m)
{
    uint32_t state = irq_save();
    struct task *t = current_task, *next = NULL;

    if (m->owner != t)
        kpanic("mutex unlocked by task %d (%s), which does not hold it", t->id, t->name);
    if (!list_empty(&m->waiters.tasks)) {
        next = list_entry(m->waiters.tasks.next, struct task, link);
        make_ready(next);
    }
    m->owner = m->handoff ? next : NULL;
    m->handoff = 0;
    set_priority(t, t->base_priority);
    irq_restore(state);
}

size_t task_stack_unused(const struct task *t)
{
    const uint32_t *word = t->stack;
    size_t n = 0;

    while (n < t->stack_size / sizeof *word && word[n] == STACK_FILL)
        n++;
    return n * sizeof *word;
}

void sched_dump(void)
{
    static const char *const states[] = { "ready", "sleep", "dead", "run" };
    // What is printed is copied out first, because printing takes milliseconds a line and the
    // list can only be trusted while no other task runs.
    static struct {
        const char *name;
        uint32_t run_ticks, switches;
        size_t unused;
        int id;
        uint8_t priority, state;
    } rows[32];
    static struct mutex rows_lock = MUTEX_INIT(rows_lock);
    unsigned count = 0, missed = 0;

    mutex_lock(&rows_lock);
    preempt_disable();
    for (struct list *pos = all_tasks.next; pos != &all_tasks; pos = pos->next) {
        const struct task *t = list_entry(pos, struct task, all);

        if (count == count_of(rows)) {
            missed++;
            continue;
        }
        rows[count].name = t->name;
        rows[count].run_ticks = t->run_ticks;
        rows[count].switches = t->switches;
        rows[count].unused = task_stack_unused(t);
        rows[count].id = t->id;
        rows[count].priority = t->priority;
        rows[count].state = t == current_task ? 3 : t->state;
        count++;
    }
    preempt_enable();

    kprintf("tasks:  id pri state  ticks switches stack-unused name\n");
    for (unsigned i = 0; i < count; i++)
        kprintf("       %3d %3u %-5s %6lu %8lu %12u %s\n", rows[i].id, rows[i].priority, states[rows[i].state],
                (unsigned long)rows[i].run_ticks, (unsigned long)rows[i].switches, (unsigned)rows[i].unused,
                rows[i].name);
    if (missed)
        kprintf("       and %u more\n", missed);
    mutex_unlock(&rows_lock);
}
