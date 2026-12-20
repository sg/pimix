// What the kernel sources under test need from the rest of the kernel.

#include "core/lock.h"

void preempt_disable(void)
{
}

void preempt_enable(void)
{
}

// Nothing in these tests belongs to a session or is sent a signal.
#include "tty/tty.h"

int tty_job_signals;

void tty_job_signal(struct tty *tty, int sig)
{
    (void)tty;
    tty_job_signals |= 1 << sig;
}

int tty_job_check(struct tty *tty, int sig)
{
    (void)tty;
    (void)sig;
    return 0;
}

void tty_job_open(struct tty *tty, uint32_t flags)
{
    (void)tty;
    (void)flags;
}

int tty_job_ioctl(struct tty *tty, unsigned long request, void *arg)
{
    (void)tty;
    (void)request;
    (void)arg;
    return -25;
}

struct tty *tty_job_controlling(void)
{
    return 0;
}
