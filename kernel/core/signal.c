// Signals: sending them, and what happens to a process when one arrives.

#include "core/signal.h"

#include <errno.h>
#include <string.h>

#include "core/arch.h"
#include "core/kprintf.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/uaccess.h"

// What a signal does to a process that has not said otherwise.
enum { ACT_END, ACT_IGNORE, ACT_STOP, ACT_CONTINUE };

static int default_action(int sig)
{
    switch (sig) {
    case PIMIX_SIGCHLD:
    case PIMIX_SIGURG:
    case PIMIX_SIGWINCH: return ACT_IGNORE;
    case PIMIX_SIGSTOP:
    case PIMIX_SIGTSTP:
    case PIMIX_SIGTTIN:
    case PIMIX_SIGTTOU: return ACT_STOP;
    case PIMIX_SIGCONT: return ACT_CONTINUE;
    default: return ACT_END;
    }
}

static int ignored(const struct process *p, int sig)
{
    uint32_t handler = p->sig_action[sig].handler;

    if (SIG_BIT(sig) & SIG_FIXED)
        return 0;
    return handler == PIMIX_SIG_IGN || (handler == PIMIX_SIG_DFL && default_action(sig) == ACT_IGNORE);
}

int signal_ignored_or_blocked(int sig)
{
    const struct process *p = process_current();

    return ignored(p, sig) || (p->sig_blocked & SIG_BIT(sig)) != 0;
}

// Has the process's task look at its signals as soon as it can.
static void notice(struct process *p)
{
    if (p->task && (p->sig_pending & ~p->sig_blocked))
        task_signal(p->task);
}

static void resume(struct process *p)
{
    if (!p->stopped)
        return;
    p->stopped = 0;
    p->continued = 1;
    waitq_wake_all(&p->stop_wait);
    if (p->parent) {
        waitq_wake_all(&p->parent->child_wait);
        if (!(p->parent->sig_action[PIMIX_SIGCHLD].flags & PIMIX_SA_NOCLDSTOP))
            signal_send(p->parent, PIMIX_SIGCHLD);
    }
}

void signal_send(struct process *p, int sig)
{
    if (sig == 0 || p->state != PROC_ALIVE || !p->task)
        return;
    // nothing that would end init is ever sent to it
    if (process_is_init(p) && p->sig_action[sig].handler <= PIMIX_SIG_IGN && sig != PIMIX_SIGCONT)
        return;

    // a stop and a continue each cancel the other if it has not yet been acted on
    if (sig == PIMIX_SIGCONT) {
        p->sig_pending &= ~SIG_STOPS;
        resume(p);
    } else if (SIG_BIT(sig) & SIG_STOPS) {
        p->sig_pending &= ~SIG_BIT(PIMIX_SIGCONT);
    }
    if (ignored(p, sig))
        return;
    p->sig_pending |= SIG_BIT(sig);
    // a stopped process acts on nothing until it is continued, except on being killed
    if (p->stopped && sig == PIMIX_SIGKILL)
        waitq_wake_all(&p->stop_wait);
    notice(p);
}

struct group_send {
    int pgid;
    int sig;
    int count;
    const struct process *except;
    // the process that asked, for kill(); NULL when the kernel itself sends
    const struct process *from;
    int refused;
};

// A process may signal those of its own user, and root may signal anyone. A stopped job can
// be continued by anything in its session, which is how a shell continues a set-user-id
// program it started.
static int may_signal(const struct process *from, const struct process *to, int sig)
{
    const struct cred *c = &from->cred;

    return c->euid == 0 || c->uid == to->cred.uid || c->euid == to->cred.uid ||
           (sig == PIMIX_SIGCONT && from->sid == to->sid);
}

static void send_checked(struct process *p, struct group_send *g)
{
    if (g->from && !may_signal(g->from, p, g->sig)) {
        g->refused++;
        return;
    }
    g->count++;
    // signal 0 only asks whether the process is there to be signalled
    if (g->sig)
        signal_send(p, g->sig);
}

static void send_if_in_group(struct process *p, void *arg)
{
    struct group_send *g = arg;

    if (p->pgid == g->pgid && p->state == PROC_ALIVE)
        send_checked(p, g);
}

int signal_send_group(int pgid, int sig)
{
    struct group_send g = { .pgid = pgid, .sig = sig };

    if (pgid <= 0)
        return 0;
    process_each(send_if_in_group, &g);
    return g.count;
}

static void send_to_all(struct process *p, void *arg)
{
    struct group_send *g = arg;

    if (p->pid > 1 && p != g->except && p->state == PROC_ALIVE)
        send_checked(p, g);
}

int signal_kill(int pid, int sig)
{
    struct process *self = process_current();

    if (sig < 0 || sig >= PIMIX_NSIG)
        return -EINVAL;
    if (pid > 0) {
        struct process *p = process_find(pid);

        if (!p)
            return -ESRCH;
        if (!may_signal(self, p, sig))
            return -EPERM;
        if (sig)
            signal_send(p, sig);
        return 0;
    }

    struct group_send g = { .sig = sig, .from = self };

    if (pid == -1) {
        g.except = self;
        process_each(send_to_all, &g);
    } else {
        g.pgid = pid == 0 ? self->pgid : -pid;
        if (g.pgid > 0)
            process_each(send_if_in_group, &g);
    }
    return g.count ? 0 : g.refused ? -EPERM : -ESRCH;
}

// ---- signals asked for by interrupt handlers

#define POSTED_MAX 16

static struct posted {
    int16_t target;
    uint8_t sig;
    uint8_t group;
} posted[POSTED_MAX];
static unsigned posted_head, posted_count;
static struct waitq posted_wait = WAITQ_INIT(posted_wait);

static void post(int target, int sig, int group)
{
    uint32_t state = irq_save();

    // with the list full the signal is lost, which takes sixteen keys typed before any task ran
    if (target > 0 && posted_count < POSTED_MAX) {
        posted[(posted_head + posted_count++) % POSTED_MAX] =
            (struct posted){ .target = (int16_t)target, .sig = (uint8_t)sig, .group = (uint8_t)group };
        waitq_wake_one(&posted_wait);
    }
    irq_restore(state);
}

void signal_post_group(int pgid, int sig)
{
    post(pgid, sig, 1);
}

void signal_post(int pid, int sig)
{
    post(pid, sig, 0);
}

static void sender(void *arg)
{
    (void)arg;
    for (;;) {
        uint32_t state = irq_save();

        while (!posted_count)
            waitq_sleep(&posted_wait, 0);
        struct posted one = posted[posted_head];
        posted_head = (posted_head + 1) % POSTED_MAX;
        posted_count--;
        irq_restore(state);

        preempt_disable();
        if (one.group) {
            signal_send_group(one.target, one.sig);
        } else {
            struct process *p = process_find(one.target);

            if (p)
                signal_send(p, one.sig);
        }
        preempt_enable();
    }
}

void signal_init(void)
{
    kthread_create("signals", sender, NULL, PRIO_HIGH, KSTACK_SIZE);
}

// ---- acting on a signal

// What the kernel leaves on a program's stack above the exception frame that starts a handler,
// for sigreturn() to put the program back where it was.
struct sigrecord {
    uint32_t magic;
    // where the exception frame of the code that was interrupted is
    uint32_t psp;
    uint32_t blocked;
    uint32_t exc_return;
    // what a handler that asked for it is given to say which signal this is
    struct {
        int32_t signo;
        int32_t code;
        uint32_t value;
    } info;
    uint32_t r9;
};

#define SIGRECORD_MAGIC 0x53494752
// the place of r9 in struct uregs
#define R9              5
#define XPSR_THUMB      (1u << 24)
#define FRAME_BASIC     (8 * 4)
// with s0-s15, FPSCR and a reserved word
#define FRAME_EXTENDED  (26 * 4)

static size_t frame_size(const struct task *t)
{
    return (t->uregs.exc_return & 0x10) ? FRAME_BASIC : FRAME_EXTENDED;
}

// Makes the program run the handler next, with a return to the code it was in arranged for
// when the handler ends. Returns -1 if the program's stack has no room.
static int start_handler(struct process *p, int sig, const struct pimix_sigaction *act)
{
    struct task *t = current_task;
    size_t size = frame_size(t);
    // an exception frame must start at a multiple of 8, and so must the stack as a function
    // finds it, which is where the record is
    uint32_t record_at = (t->uregs.psp - sizeof(struct sigrecord)) & ~7u;
    uint32_t frame_at = record_at - size;
    struct sigrecord *record = (struct sigrecord *)record_at;
    uint32_t *frame = (uint32_t *)frame_at;

    _Static_assert(sizeof(struct sigrecord) % 8 == 0, "the record keeps the stack aligned");
    if (frame_at < t->ustack_limit || frame_at > t->uregs.psp || !user_writable(frame, t->uregs.psp - frame_at))
        return -1;

    record->magic = SIGRECORD_MAGIC;
    record->psp = t->uregs.psp;
    // after sigsuspend() the handler runs under the mask that call was given, and the mask it
    // replaced comes back when the handler returns
    record->blocked = p->sig_restore ? p->sig_saved : p->sig_blocked;
    p->sig_restore = 0;
    record->exc_return = t->uregs.exc_return;
    record->info.signo = sig;
    record->info.code = 0;
    record->info.value = 0;
    // The handler finds the program's data through r9, which code written in assembly, such as the compiler's
    // division of 64-bit numbers, may be using for something else.
    record->r9 = t->uregs.r4_r11[R9];
    t->uregs.r4_r11[R9] = (uint32_t)p->block;

    memset(frame, 0, size);
    frame[0] = (uint32_t)sig;
    frame[1] = (act->flags & PIMIX_SA_SIGINFO) ? (uint32_t)&record->info : 0;
    // lr: where the handler returns to, which is code in the C library that calls sigreturn()
    frame[5] = act->restorer | 1;
    frame[6] = act->handler & ~1u;
    frame[7] = XPSR_THUMB;
    t->uregs.psp = frame_at;

    p->sig_blocked |= act->mask & ~SIG_FIXED;
    if (!(act->flags & PIMIX_SA_NODEFER))
        p->sig_blocked |= SIG_BIT(sig);
    return 0;
}

long signal_return(void)
{
    struct task *t = current_task;
    struct process *p = t->proc;
    const uint32_t *frame = (const uint32_t *)t->uregs.psp;
    // the handler returned with the stack as it found it, and this call's own exception frame
    // is all that is below the record
    const struct sigrecord *record =
        (const struct sigrecord *)(t->uregs.psp + frame_size(t) + ((frame[7] & (1u << 9)) ? 4 : 0));

    if (!user_readable(record, sizeof *record) || record->magic != SIGRECORD_MAGIC)
        goto bad;

    uint32_t exc_return = (t->uregs.exc_return & ~0x10u) | (record->exc_return & 0x10);
    size_t size = (exc_return & 0x10) ? FRAME_BASIC : FRAME_EXTENDED;
    uint32_t *back = (uint32_t *)record->psp;

    if ((record->psp & 3) || !user_writable(back, size))
        goto bad;
    // the program could have written anything here: it goes back to thread mode, in Thumb
    // state, whatever it says
    back[7] = (back[7] & ~0x1ffu) | XPSR_THUMB;
    t->uregs.psp = record->psp;
    t->uregs.exc_return = exc_return;
    t->uregs.r4_r11[R9] = record->r9;
    p->sig_blocked = record->blocked & ~SIG_FIXED;
    notice(p);
    return 0;

bad:
    kprintf("pid %d (%s) killed: returned from a signal handler with its stack damaged\n", p->pid, p->name);
    process_exit(STATUS_SIGNALED(PIMIX_SIGSEGV));
}

// Stops the calling process until it is continued or killed.
static void stop(struct process *p, int sig)
{
    p->stopped = (uint8_t)sig;
    p->stop_reported = 0;
    if (p->parent) {
        waitq_wake_all(&p->parent->child_wait);
        if (!(p->parent->sig_action[PIMIX_SIGCHLD].flags & PIMIX_SA_NOCLDSTOP))
            signal_send(p->parent, PIMIX_SIGCHLD);
    }

    uint32_t state = irq_save();
    while (p->stopped && !(p->sig_pending & SIG_BIT(PIMIX_SIGKILL)))
        waitq_sleep(&p->stop_wait, 0);
    irq_restore(state);
    p->stopped = 0;
}

void signal_deliver(uint32_t *frame, int interrupted, uint32_t a0)
{
    struct task *t = current_task;
    struct process *p = t->proc;
    // a call that a signal cut short is made again, unless a handler runs that did not ask
    // for that or the call is one that a handler always ends
    int again = interrupted, handlers = 0;

    for (;;) {
        uint32_t ready = p->sig_pending & ~p->sig_blocked;
        int sig;

        if (!ready) {
            // sigsuspend() with no handler run: the mask it replaced comes back, which may
            // let through a signal that was waiting
            if (p->sig_restore) {
                p->sig_restore = 0;
                p->sig_blocked = p->sig_saved;
                continue;
            }
            break;
        }
        if (ready & SIG_BIT(PIMIX_SIGKILL))
            sig = PIMIX_SIGKILL;
        else
            sig = __builtin_ctz(ready);
        p->sig_pending &= ~SIG_BIT(sig);

        struct pimix_sigaction act = p->sig_action[sig];
        if (SIG_BIT(sig) & SIG_FIXED)
            act.handler = PIMIX_SIG_DFL;
        if (act.handler == PIMIX_SIG_IGN)
            continue;
        if (act.handler == PIMIX_SIG_DFL) {
            switch (default_action(sig)) {
            case ACT_IGNORE:
            case ACT_CONTINUE: continue;
            case ACT_STOP: stop(p, sig); continue;
            default: process_exit(STATUS_SIGNALED(sig));
            }
        }
        if (!(act.flags & PIMIX_SA_RESTART) || p->sys_no_restart)
            again = 0;
        if (act.flags & PIMIX_SA_RESETHAND)
            p->sig_action[sig].handler = PIMIX_SIG_DFL;
        handlers++;
        if (start_handler(p, sig, &act) < 0) {
            kprintf("pid %d (%s) killed: no room on its stack to handle signal %d\n", p->pid, p->name, sig);
            process_exit(STATUS_SIGNALED(PIMIX_SIGSEGV));
        }
    }
    t->signal_due = 0;

    if (again && frame) {
        // back to the svc instruction, with its first argument as it was
        frame[0] = a0;
        frame[6] -= 2;
        // with a handler to run first, the next call made is the handler's and not this one
        p->sys_restarted = !handlers;
    }
}

void signal_fault(int sig)
{
    struct process *p = current_task->proc;

    if (p->sig_action[sig].handler > PIMIX_SIG_IGN && !(p->sig_blocked & SIG_BIT(sig))) {
        p->sig_pending |= SIG_BIT(sig);
        signal_deliver(NULL, 0, 0);
        return;
    }
    process_exit(STATUS_SIGNALED(sig));
}

// ---- what a process asks for

long signal_action(int sig, const struct pimix_sigaction *act, struct pimix_sigaction *old)
{
    struct process *p = process_current();

    if (sig < 1 || sig >= PIMIX_NSIG)
        return -EINVAL;
    if (act && (SIG_BIT(sig) & SIG_FIXED))
        return -EINVAL;

    struct pimix_sigaction was = p->sig_action[sig];
    if (act) {
        p->sig_action[sig] = *act;
        // one that is now ignored is no longer waiting
        if (ignored(p, sig))
            p->sig_pending &= ~SIG_BIT(sig);
    }
    if (old)
        *old = was;
    return 0;
}

long signal_mask(int how, const uint32_t *set, uint32_t *old)
{
    struct process *p = process_current();
    uint32_t was = p->sig_blocked;

    if (set) {
        switch (how) {
        case PIMIX_SIG_BLOCK: p->sig_blocked |= *set; break;
        case PIMIX_SIG_UNBLOCK: p->sig_blocked &= ~*set; break;
        case PIMIX_SIG_SETMASK: p->sig_blocked = *set; break;
        default: return -EINVAL;
        }
        p->sig_blocked &= ~SIG_FIXED;
        notice(p);
    }
    if (old)
        *old = was;
    return 0;
}

long signal_suspend(uint32_t mask)
{
    static struct waitq nobody = WAITQ_INIT(nobody);
    struct process *p = process_current();

    p->sig_saved = p->sig_blocked;
    p->sig_restore = 1;
    p->sig_blocked = mask & ~SIG_FIXED;
    p->sys_no_restart = 1;
    notice(p);

    // Signals are sent only by tasks, none of which runs between the test and the sleep.
    uint32_t state = irq_save();
    while (!(p->sig_pending & ~p->sig_blocked)) {
        current_task->signal_due = 0;
        waitq_sleep_signal(&nobody, 0);
    }
    irq_restore(state);
    return -EINTR;
}

static void alarm_rings(void *arg)
{
    struct process *p = arg;

    signal_post(p->pid, PIMIX_SIGALRM);
}

long signal_alarm(uint32_t seconds)
{
    struct process *p = process_current();
    uint32_t now = sched_ticks(), left = 0;

    if (ktimer_pending(&p->alarm)) {
        left = (p->alarm_at - now + HZ - 1) / HZ;
        ktimer_cancel(&p->alarm);
    }
    if (seconds) {
        if (seconds > 0x7fffffff / HZ)
            seconds = 0x7fffffff / HZ;
        p->alarm_at = now + seconds * HZ;
        ktimer_start(&p->alarm, seconds * HZ);
    }
    return (long)left;
}

void signal_inherit(struct process *child, const struct process *parent)
{
    child->sig_blocked = parent->sig_blocked;
    memcpy(child->sig_action, parent->sig_action, sizeof child->sig_action);
    child->pgid = parent->pgid;
    child->sid = parent->sid;
    child->ctty = parent->ctty;
    list_init(&child->stop_wait.tasks);
    ktimer_init(&child->alarm, alarm_rings, child);
}

void signal_exec(struct process *p)
{
    // the functions that handled signals are not in the new program; what was ignored still is
    for (int sig = 1; sig < PIMIX_NSIG; sig++) {
        if (p->sig_action[sig].handler != PIMIX_SIG_IGN)
            p->sig_action[sig].handler = PIMIX_SIG_DFL;
        p->sig_action[sig].flags = 0;
        p->sig_action[sig].mask = 0;
    }
}

void signal_release(struct process *p)
{
    ktimer_cancel(&p->alarm);
    p->sig_pending = 0;
}
