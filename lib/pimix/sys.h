#ifndef PIMIX_LIB_SYS_H
#define PIMIX_LIB_SYS_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <pimix/abi.h>

// The system calls as the kernel gives them: the result is a negative errno value on failure.
void __sys_exit(int code) __attribute__((noreturn));
long __sys_waitpid(int pid, int *status, int options);
long __sys_getpid(void);
long __sys_getppid(void);
long __sys_brk(uintptr_t addr);
long __sys_sched_yield(void);
long __sys_nanosleep(const struct pimix_timespec *req, struct pimix_timespec *rem);
long __sys_write(int fd, const void *buf, size_t n);
long __sys_selftest(long a, long b, long c, long d, long e, long f);

// Turns a system call's result into what C callers expect: -1 with errno set on failure.
static inline long __result(long r)
{
    if (r < 0 && r >= -4095) {
        errno = (int)-r;
        return -1;
    }
    return r;
}

#endif
