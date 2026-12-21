#include "core/ktime.h"

#include "hardware/powman.h"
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
    // the chip's always-on timer keeps the time through a restart, though not without power
    powman_timer_set_ms(real_us / 1000);
}

void ktime_init(void)
{
    uint64_t kept_us = powman_timer_get_ms() * 1000;

    if (powman_timer_is_running() && kept_us > real_offset_us) {
        real_offset_us = kept_us - time_us_64();
    } else {
        powman_timer_set_1khz_tick_source_xosc();
        powman_timer_set_ms(ktime_real_us() / 1000);
        powman_timer_start();
    }
}

int64_t ktime_seconds(void)
{
    return (int64_t)(ktime_real_us() / 1000000);
}
