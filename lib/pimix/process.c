#include <sys/types.h>
#include <sys/wait.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include "sys.h"

void _exit(int code)
{
    __sys_exit(code);
}

// Where vfork() goes with the kernel's refusal; there is no child to share the stack with.
pid_t __vfork_failed(long error)
{
    return (pid_t)__result(error);
}

pid_t getpid(void)
{
    return (pid_t)__sys_getpid();
}

pid_t getppid(void)
{
    return (pid_t)__sys_getppid();
}

pid_t waitpid(pid_t pid, int *status, int options)
{
    return (pid_t)__result(__sys_waitpid(pid, status, options));
}

pid_t wait(int *status)
{
    return waitpid(-1, status, 0);
}

int sched_yield(void)
{
    return (int)__result(__sys_sched_yield());
}

int nanosleep(const struct timespec *req, struct timespec *rem)
{
    struct pimix_timespec ts = { .sec = req->tv_sec, .nsec = (int32_t)req->tv_nsec }, left = { 0 };
    long r = __sys_nanosleep(&ts, &left);

    // what was left of a sleep that a signal cut short
    if (rem) {
        rem->tv_sec = (time_t)left.sec;
        rem->tv_nsec = left.nsec;
    }
    return (int)__result(r);
}

int setpgid(pid_t pid, pid_t pgid)
{
    return (int)__result(__sys_setpgid(pid, pgid));
}

pid_t getpgid(pid_t pid)
{
    return (pid_t)__result(__sys_getpgid(pid));
}

pid_t getpgrp(void)
{
    return (pid_t)__sys_getpgid(0);
}

pid_t setsid(void)
{
    return (pid_t)__result(__sys_setsid());
}

pid_t getsid(pid_t pid)
{
    return (pid_t)__result(__sys_getsid(pid));
}

int usleep(useconds_t usec)
{
    struct timespec ts = { .tv_sec = usec / 1000000, .tv_nsec = (long)(usec % 1000000) * 1000 };

    return nanosleep(&ts, NULL);
}

void *sbrk(ptrdiff_t increment)
{
    static uintptr_t end;

    if (!end)
        end = (uintptr_t)__sys_brk(0);

    uintptr_t wanted = end + (uintptr_t)increment;
    // the kernel answers with the end of the heap, which has not moved if it refused
    if ((uintptr_t)__sys_brk(wanted) != wanted) {
        errno = ENOMEM;
        return (void *)-1;
    }

    void *old = (void *)end;
    end = wanted;
    return old;
}
