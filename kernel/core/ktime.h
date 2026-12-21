#ifndef PIMIX_CORE_KTIME_H
#define PIMIX_CORE_KTIME_H

#include <stdint.h>

// Microseconds since the system started.
uint64_t ktime_monotonic_us(void);
// Microseconds since 1970, which is only as right as the last ktime_set(): the board has no
// clock that keeps time while it is off.
uint64_t ktime_real_us(void);
void ktime_set(uint64_t real_us);
// Takes the time from the chip's always-on timer if a restart left it running, and starts
// that timer if not.
void ktime_init(void);
// Seconds since 1970, for file times.
int64_t ktime_seconds(void);

#endif
