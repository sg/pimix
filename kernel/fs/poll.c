#include "fs/poll.h"
#include <errno.h>
#include "core/arch.h"
#include "core/sched.h"
#include "fs/vfs.h"

// Every task that waits in poll() sleeps here and looks at its files again whenever any file
// changes, which costs little while few tasks wait.
static struct waitq waiting = WAITQ_INIT(waiting);

void poll_notify(void)
{
    waitq_wake_all(&waiting);
}

// Interrupts are off.
static unsigned look(struct pimix_pollfd *fds, unsigned count)
{
    unsigned ready = 0;

    for (unsigned i = 0; i < count; i++) {
        struct pimix_pollfd *p = &fds[i];
        struct file *f;

        p->revents = 0;
        if (p->fd < 0)
            continue;
        f = fd_file(p->fd);
        if (!f) {
            p->revents = PIMIX_POLLNVAL;
        } else {
            // a file that cannot say is one that never makes its reader or writer wait
            unsigned now = f->ops->poll ? f->ops->poll(f) : PIMIX_POLLIN | PIMIX_POLLOUT;

            p->revents = (int16_t)(now & ((unsigned)p->events | PIMIX_POLLERR | PIMIX_POLLHUP));
        }
        if (p->revents)
            ready++;
    }
    return ready;
}

long vfs_poll(struct pimix_pollfd *fds, unsigned count, int timeout_ms)
{
    uint32_t end = sched_ticks() + MS_TO_TICKS((uint32_t)(timeout_ms > 0 ? timeout_ms : 0));

    for (;;) {
        uint32_t state = irq_save();
        unsigned ready = look(fds, count);
        int32_t left = (int32_t)(end - sched_ticks());
        int woken;

        if (ready || timeout_ms == 0 || (timeout_ms > 0 && left <= 0)) {
            irq_restore(state);
            return (long)ready;
        }
        woken = waitq_sleep_signal(&waiting, timeout_ms > 0 ? (uint32_t)left : 0);
        irq_restore(state);
        if (woken == -EINTR)
            return -EINTR;
    }
}
