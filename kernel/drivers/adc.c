#include "drivers/adc.h"

#include <stdio.h>

#include "core/sched.h"
#include "fs/dev.h"
#include "hardware/adc.h"

// The header's pin 28 is wired to GPIO42 as well, which is the converter's channel 2; the
// board has a third of its supply voltage on channel 3.
#define HEADER_CHANNEL 2
#define HEADER_GPIO    42
#define VSYS_CHANNEL   3
#define VSYS_GPIO      43
#define VSYS_DIVIDER   3
// the converter's full scale, which is the 3.3 V supply
#define FULL_SCALE_MV  3300u

enum { DEV_PIN, DEV_VSYS, DEV_TEMP };

static struct mutex lock = MUTEX_INIT(lock);

static unsigned millivolts(unsigned channel)
{
    unsigned raw;

    mutex_lock(&lock);
    adc_select_input(channel);
    raw = adc_read();
    mutex_unlock(&lock);
    return raw * FULL_SCALE_MV / 4096;
}

static long adc_dev_read(struct file *f, void *buf, size_t n)
{
    char text[16];

    // a read that goes on with a line already begun does not measure again
    if (f->offset)
        return 0;
    switch ((uintptr_t)f->data) {
    case DEV_PIN:
        snprintf(text, sizeof text, "%u\n", millivolts(HEADER_CHANNEL));
        break;
    case DEV_VSYS:
        snprintf(text, sizeof text, "%u\n", millivolts(VSYS_CHANNEL) * VSYS_DIVIDER);
        break;
    default: {
        // the sensor gives 706 mV at 27 C and 1.721 mV less for each degree above that
        int tenths = 270 - ((int)millivolts(ADC_TEMPERATURE_CHANNEL_NUM) - 706) * 10000 / 1721;

        snprintf(text, sizeof text, "%s%d.%d\n", tenths < 0 ? "-" : "", (tenths < 0 ? -tenths : tenths) / 10,
                 (tenths < 0 ? -tenths : tenths) % 10);
        break;
    }
    }
    return dev_read_text(f, buf, n, text);
}

static const struct file_ops adc_ops = { .read = adc_dev_read };

int adc_dev_init(void)
{
    int err;

    adc_init();
    adc_gpio_init(HEADER_GPIO);
    adc_gpio_init(VSYS_GPIO);
    adc_set_temp_sensor_enabled(true);
    err = dev_register("adc/2", &adc_ops, 0444, (void *)DEV_PIN);
    if (!err)
        err = dev_register("adc/vsys", &adc_ops, 0444, (void *)DEV_VSYS);
    if (!err)
        err = dev_register("adc/temp", &adc_ops, 0444, (void *)DEV_TEMP);
    return err;
}
