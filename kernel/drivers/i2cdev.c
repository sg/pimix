#include "drivers/i2cdev.h"

#include <errno.h>

#include "core/sched.h"
#include "core/uaccess.h"
#include "drivers/i2c.h"
#include "drivers/pins.h"
#include "fs/dev.h"
#include "hardware/gpio.h"
#include "pimix/abi.h"

// The bus has pins 4 (SDA) and 5 (SCL) for as long as a program has the device open, and
// gives them back when the last closes it.

#define OWNER      "i2c0"
#define PIN_SDA    4
#define PIN_SCL    5
#define HZ_DEFAULT 100000u
#define HZ_MIN     10000u
#define HZ_MAX     1000000u
#define BYTES_MAX  4096u

static const unsigned char bus_pins[] = { PIN_SDA, PIN_SCL };
static struct i2c_bus *bus;
static unsigned opens;

static int i2c_dev_open(struct file *f)
{
    (void)f;
    if (!opens) {
        int err = pins_claim(bus_pins, sizeof bus_pins, OWNER);

        if (err)
            return err;
        if (!bus) {
            bus = i2c_bus_init(0, PIN_SDA, PIN_SCL, HZ_DEFAULT);
            if (!bus) {
                pins_release(bus_pins, sizeof bus_pins, OWNER);
                return -ENXIO;
            }
        } else {
            i2c_bus_set_speed(bus, HZ_DEFAULT);
        }
        for (unsigned i = 0; i < sizeof bus_pins; i++) {
            gpio_set_function(bus_pins[i], GPIO_FUNC_I2C);
            gpio_pull_up(bus_pins[i]);
        }
    }
    opens++;
    return 0;
}

static void i2c_dev_close(struct file *f)
{
    (void)f;
    if (--opens)
        return;
    for (unsigned i = 0; i < sizeof bus_pins; i++)
        gpio_deinit(bus_pins[i]);
    pins_release(bus_pins, sizeof bus_pins, OWNER);
}

static int i2c_dev_ioctl(struct file *f, unsigned long request, void *arg)
{
    struct pimix_i2c_transfer *t = arg;

    (void)f;
    switch (request) {
    case PIMIX_I2C_SPEED: {
        uint32_t *hz = arg;

        if (!user_readable(arg, sizeof *hz))
            return -EFAULT;
        if (*hz < HZ_MIN || *hz > HZ_MAX)
            return -EINVAL;
        i2c_bus_set_speed(bus, *hz);
        return 0;
    }
    case PIMIX_I2C_TRANSFER:
        if (!user_readable(arg, sizeof *t))
            return -EFAULT;
        // the addresses below 8 and above 0x77 mean other things on the bus than a device
        if (t->address < 8 || t->address > 0x77 || t->write_bytes > BYTES_MAX || t->read_bytes > BYTES_MAX)
            return -EINVAL;
        if ((t->write_bytes && !user_readable(t->write, t->write_bytes)) ||
            (t->read_bytes && !user_writable(t->read, t->read_bytes)))
            return -EFAULT;
        return i2c_transfer(bus, (uint8_t)t->address, t->write, t->write_bytes, t->read, t->read_bytes,
                            !(t->flags & PIMIX_I2C_STOP_BETWEEN));
    default:
        return -ENOTTY;
    }
}

static const struct file_ops i2c_dev_ops = { .open = i2c_dev_open, .close = i2c_dev_close, .ioctl = i2c_dev_ioctl };

int i2c_dev_init(void)
{
    return dev_register("i2c0", &i2c_dev_ops, 0660, NULL);
}
