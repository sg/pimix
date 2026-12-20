// Signals.

#include <errno.h>
#include <signal.h>
#include <unistd.h>

#include "sys.h"

// Where a handler returns to: it asks the kernel to put the program back where it was.
void __sigreturn(void);

int sigaction(int sig, const struct sigaction *restrict act, struct sigaction *restrict old)
{
    struct pimix_sigaction to, from;

    if (act) {
        to.handler = (uint32_t)(uintptr_t)act->sa_handler;
        to.mask = (uint32_t)act->sa_mask;
        to.flags = (uint32_t)act->sa_flags;
        to.restorer = (uint32_t)(uintptr_t)__sigreturn;
    }
    if (__result(__sys_sigaction(sig, act ? &to : NULL, old ? &from : NULL)) < 0)
        return -1;
    if (old) {
        old->sa_handler = (_sig_func_ptr)(uintptr_t)from.handler;
        old->sa_mask = from.mask;
        old->sa_flags = (int)from.flags;
    }
    return 0;
}

// As on BSD and Linux: the handler stays in place, and a system call it interrupts goes on.
_sig_func_ptr signal(int sig, _sig_func_ptr handler)
{
    struct sigaction act = { .sa_handler = handler, .sa_flags = SA_RESTART }, old;

    return sigaction(sig, &act, &old) < 0 ? SIG_ERR : old.sa_handler;
}

int kill(pid_t pid, int sig)
{
    return (int)__result(__sys_kill(pid, sig));
}

int killpg(pid_t group, int sig)
{
    if (group < 0) {
        errno = EINVAL;
        return -1;
    }
    return kill(-group, sig);
}

int raise(int sig)
{
    return kill(getpid(), sig);
}

int sigprocmask(int how, const sigset_t *restrict set, sigset_t *restrict old)
{
    _Static_assert(sizeof(sigset_t) == 4, "the kernel's set of signals is one word");
    return (int)__result(__sys_sigprocmask(how, set, old));
}

int sigpending(sigset_t *set)
{
    return (int)__result(__sys_sigpending(set));
}

int sigsuspend(const sigset_t *mask)
{
    return (int)__result(__sys_sigsuspend(mask));
}

int pause(void)
{
    sigset_t mask;

    sigprocmask(SIG_BLOCK, NULL, &mask);
    return sigsuspend(&mask);
}

unsigned alarm(unsigned seconds)
{
    return (unsigned)__sys_alarm(seconds);
}
