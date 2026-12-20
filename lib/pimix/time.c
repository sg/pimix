#include <sys/time.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>

#include "sys.h"

int clock_gettime(clockid_t clock, struct timespec *ts)
{
    struct pimix_timespec raw;

    if (__result(__sys_clock_gettime((int)clock, &raw)) < 0)
        return -1;
    ts->tv_sec = raw.sec;
    ts->tv_nsec = raw.nsec;
    return 0;
}

int clock_settime(clockid_t clock, const struct timespec *ts)
{
    struct pimix_timespec raw = { .sec = ts->tv_sec, .nsec = (int32_t)ts->tv_nsec };

    return (int)__result(__sys_clock_settime((int)clock, &raw));
}

int gettimeofday(struct timeval *tv, void *zone)
{
    struct timespec ts;

    (void)zone;
    if (clock_gettime(CLOCK_REALTIME, &ts) < 0)
        return -1;
    tv->tv_sec = ts.tv_sec;
    tv->tv_usec = ts.tv_nsec / 1000;
    return 0;
}

int settimeofday(const struct timeval *tv, const struct timezone *zone)
{
    struct timespec ts = { .tv_sec = tv->tv_sec, .tv_nsec = (long)tv->tv_usec * 1000 };

    (void)zone;
    return clock_settime(CLOCK_REALTIME, &ts);
}

// All of a process's time is counted as spent in the program, none in the kernel for it.
clock_t times(struct tms *buf)
{
    struct pimix_tms raw;
    long now = __sys_times(&raw);

    if (buf) {
        buf->tms_utime = raw.self;
        buf->tms_stime = 0;
        buf->tms_cutime = raw.children;
        buf->tms_cstime = 0;
    }
    return (clock_t)now;
}

clock_t clock(void)
{
    struct pimix_tms raw;

    __sys_times(&raw);
    return (clock_t)raw.self * (CLOCKS_PER_SEC / PIMIX_CLK_TCK);
}

long sysconf(int name)
{
    switch (name) {
    case _SC_CLK_TCK: return PIMIX_CLK_TCK;
    case _SC_PAGESIZE: return 4096;
    case _SC_OPEN_MAX: return PIMIX_OPEN_MAX;
    case _SC_ARG_MAX: return PIMIX_ARG_MAX;
    default: return __fallback_sysconf(name);
    }
}
