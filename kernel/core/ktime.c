#include "core/ktime.h"

#include "pico/time.h"

// 2026-01-01, so that files made before the clock is set do not date from 1970
#define EPOCH_AT_BOOT 1767225600ull

static uint64_t real_offset_us = EPOCH_AT_BOOT * 1000000;

uint64_t ktime_monotonic_us(void)
{
    return time_us_64();
}

uint64_t ktime_real_us(void)
{
    return time_us_64() + real_offset_us;
}

void ktime_set(uint64_t real_us)
{
    real_offset_us = real_us - time_us_64();
}

int64_t ktime_seconds(void)
{
    return (int64_t)(ktime_real_us() / 1000000);
}
