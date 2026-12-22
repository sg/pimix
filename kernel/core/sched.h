#ifndef PIMIX_CORE_SCHED_H
#define PIMIX_CORE_SCHED_H

#include <stddef.h>
#include <stdint.h>

#include "board.h"
#include "core/mpu.h"
#include "core/list.h"
#include "core/lock.h"
#include "core/timer.h"

#define HZ              100
#define MS_TO_TICKS(ms) (((ms) * HZ + 999) / 1000)
#define KSTACK_SIZE     BOARD_KSTACK

// Priority 0 is the most urgent: a ready task always runs before any task of a less urgent
// priority, and tasks of one priority take turns.
#define TASK_PRIORITIES 4
#define PRIO_HIGH       0
#define PRIO_KERNEL     1
#define PRIO_USER       2
#define PRIO_LOW        3

enum task_state { TASK_READY, TASK_SLEEPING, TASK_DEAD };

// What the context switch keeps for a task that is not running, in the order switch.S expects;
// the registers the processor saves by itself on entry to an exception are on the task's stack
// at psp.
struct context {
    uint32_t r4_r11[8];
    uint32_t psp;
    uint32_t psplim;
    uint32_t control;
    uint32_t exc_return;
    uint32_t s16_s31[16];
};

// A program's registers while its task is in the kernel, in the order user_entry.S expects;
// r0-r3, r12, lr, pc and xpsr are in the exception frame on the program's stack at psp, with
// s0-s15 after them if bit 4 of exc_return is clear.
struct uregs {
    uint32_t r4_r11[8];
    uint32_t psp;
    uint32_t exc_return;
    uint32_t s16_s31[16];
};

struct process;

struct waitq {
    struct list tasks;
};
#define WAITQ_INIT(q) { { &(q).tasks, &(q).tasks } }

struct task {
    struct context ctx;
    struct uregs uregs;
    uint32_t kstack_top;
    uint32_t kstack_limit;
    // the lowest address the program's stack may reach
    uint32_t ustack_limit;
    // set when the task's process has a signal to act on, which it does on its way back to
    // its program
    uint32_t signal_due;
    // NULL for a task that only ever runs kernel code
    struct process *proc;
    // what the task's program may touch of the pool: its data, and its code if that is not in flash
    struct mem_span user_mem[2];
    // on a run queue, a wait queue or the list of dead tasks, according to state
    struct list link;
    struct list all;
    struct ktimer timer;
    const char *name;
    void *stack;
    size_t stack_size;
    uint32_t switches;
    uint32_t run_ticks;
    int id;
    uint16_t preempt_count;
    volatile uint8_t state;
    // priority is base_priority except while the task holds a mutex that a more urgent task
    // is waiting for
    uint8_t priority;
    uint8_t base_priority;
    uint8_t slice;
    uint8_t timed_out;
    uint8_t need_resched;
    uint8_t yielding;
    // asleep where a signal may wake it, and whether one did
    uint8_t interruptible;
    uint8_t interrupted;
};

// A lock that a task may hold across a sleep, not for interrupt handlers, and not to be locked
// again by the task that holds it.
struct mutex {
    struct task *owner;
    struct waitq waiters;
    uint8_t handoff;
};
#define MUTEX_INIT(m) { NULL, WAITQ_INIT((m).waiters), 0 }

extern struct task *current_task;

void sched_init(void);
// Starts the tick and turns the caller into the idle task, never returning.
void sched_start(void) __attribute__((noreturn));

// The new task starts in fn(arg) and ends when fn returns or calls kthread_exit().
struct task *kthread_create(const char *name, void (*fn)(void *), void *arg, unsigned priority,
                            size_t stack_size);
void kthread_exit(void) __attribute__((noreturn));

void sched_yield(void);
void ksleep_ticks(uint32_t ticks);
void ksleep_ms(uint32_t ms);
uint32_t sched_ticks(void);
uint32_t sched_switches(void);

// Puts the calling task to sleep on q until it is woken, or returns -ETIMEDOUT after ticks if
// ticks is not 0; interrupts must have been disabled with irq_save() since before the condition
// waited for was tested, and are enabled only while the task sleeps:
//
//     uint32_t state = irq_save();
//     while (!ready)
//         waitq_sleep(&q, 0);
//     irq_restore(state);
int waitq_sleep(struct waitq *q, uint32_t ticks);
// The same for a sleep that a signal to the task's process ends, with -EINTR; that is also
// returned at once, without sleeping, if a signal is already waiting.
int waitq_sleep_signal(struct waitq *q, uint32_t ticks);
// Tells a task that its process has a signal to act on, and wakes it from a sleep that
// signals end.
void task_signal(struct task *t);
// These may be called from interrupt handlers.
void waitq_wake_one(struct waitq *q);
void waitq_wake_all(struct waitq *q);

void mutex_lock(struct mutex *m);
void mutex_unlock(struct mutex *m);

// The bytes of a task's stack that have never been used.
size_t task_stack_unused(const struct task *t);
// Prints one line for each task.
void sched_dump(void);

#endif
