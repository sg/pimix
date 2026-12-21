#include "drivers/pwmdev.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drivers/pins.h"
#include "fs/dev.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/pwm.h"

// A pin is told "FREQUENCY [PERCENT]", the part of each wave it is high being half unless
// given, or "off". It goes on as it was told after the program has ended, and is this
// driver's until it is told "off".
//
// The chip makes the waves in slices of two outputs with one frequency between them. Pins 2
// and 3 are the outputs of one slice, and 4 and 5 of another, so the two of a pair cannot
// have different frequencies; pin 21 is the same output as pin 5, so only one of those two
// can be used at a time.

#define OWNER    "pwm"
#define HZ_MIN   10u
#define HZ_MAX   1000000u

struct pwm_pin {
    uint8_t number;
    uint8_t percent;
    // 0 while the pin is off
    uint32_t hz;
};

static struct pwm_pin pins[] = {
    { .number = 2 }, { .number = 3 }, { .number = 4 }, { .number = 5 }, { .number = 21 }, { .number = 28 },
};
#define PINS (sizeof pins / sizeof pins[0])

static long pwm_read(struct file *f, void *buf, size_t n)
{
    const struct pwm_pin *p = f->data;
    char text[24];

    if (p->hz)
        snprintf(text, sizeof text, "%u %u\n", (unsigned)p->hz, p->percent);
    else
        snprintf(text, sizeof text, "off\n");
    return dev_read_text(f, buf, n, text);
}

static void turn_off(struct pwm_pin *p)
{
    unsigned slice = pwm_gpio_to_slice_num(p->number);
    int shared = 0;

    if (!p->hz)
        return;
    p->hz = 0;
    gpio_deinit(p->number);
    pin_release(p->number, OWNER);
    for (unsigned i = 0; i < PINS; i++)
        shared |= pins[i].hz && pwm_gpio_to_slice_num(pins[i].number) == slice;
    if (!shared)
        pwm_set_enabled(slice, false);
}

static int turn_on(struct pwm_pin *p, uint32_t hz, unsigned percent)
{
    unsigned slice = pwm_gpio_to_slice_num(p->number), output = pwm_gpio_to_channel(p->number);
    int err;

    for (unsigned i = 0; i < PINS; i++) {
        const struct pwm_pin *other = &pins[i];

        if (other == p || !other->hz || pwm_gpio_to_slice_num(other->number) != slice)
            continue;
        if (pwm_gpio_to_channel(other->number) == output || other->hz != hz)
            return -EBUSY;
    }
    err = pin_claim(p->number, OWNER);
    if (err)
        return err;

    // The counter runs at the processor's clock over a divisor that has four bits after the
    // point, and a wave is up to 65536 counts: the smallest divisor that fits gives the most
    // widths to choose from.
    uint32_t clock = clock_get_hz(clk_sys);
    uint32_t divisor16 = (uint32_t)(((uint64_t)clock * 16 + (uint64_t)hz * 65536 - 1) / ((uint64_t)hz * 65536));

    if (divisor16 < 16)
        divisor16 = 16;

    uint32_t counts = (uint32_t)(((uint64_t)clock * 16 + (uint64_t)divisor16 * hz / 2) / ((uint64_t)divisor16 * hz));

    if (counts < 2)
        counts = 2;
    if (counts > 65536)
        counts = 65536;
    pwm_set_clkdiv_int_frac4(slice, (uint8_t)(divisor16 >> 4), (uint8_t)(divisor16 & 15));
    pwm_set_wrap(slice, (uint16_t)(counts - 1));
    pwm_set_chan_level(slice, output, (uint16_t)(counts * percent / 100));
    gpio_set_function(p->number, GPIO_FUNC_PWM);
    pwm_set_enabled(slice, true);
    p->hz = hz;
    p->percent = (uint8_t)percent;
    return 0;
}

static long pwm_write(struct file *f, const void *buf, size_t n)
{
    struct pwm_pin *p = f->data;
    char text[24];
    char *end;

    if (n >= sizeof text)
        return -EINVAL;
    memcpy(text, buf, n);
    text[n] = 0;
    if (!strcmp(text, "off") || !strcmp(text, "off\n")) {
        turn_off(p);
        return (long)n;
    }

    unsigned long hz = strtoul(text, &end, 10), percent = 50;

    if (end == text || hz < HZ_MIN || hz > HZ_MAX)
        return -EINVAL;
    if (*end == ' ') {
        const char *second = end + 1;

        percent = strtoul(second, &end, 10);
        if (end == second || percent > 100)
            return -EINVAL;
    }
    if (*end && strcmp(end, "\n"))
        return -EINVAL;

    int err = turn_on(p, (uint32_t)hz, (unsigned)percent);

    return err ? err : (long)n;
}

static const struct file_ops pwm_ops = { .read = pwm_read, .write = pwm_write };

int pwm_dev_init(void)
{
    int err = 0;

    for (unsigned i = 0; i < PINS && !err; i++) {
        char name[12];

        snprintf(name, sizeof name, "pwm/%u", pins[i].number);
        err = dev_register(name, &pwm_ops, 0666, &pins[i]);
    }
    return err;
}
