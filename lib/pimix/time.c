#include <sys/time.h>
#include <time.h>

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
