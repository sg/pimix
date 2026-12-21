#include "drivers/kbc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/kprintf.h"
#include "core/ktime.h"
#include "core/sched.h"
#include "drivers/i2c.h"
#include "fs/dev.h"

#define KBC_SDA   6
#define KBC_SCL   7
// the rate the controller's firmware is known to keep up with
#define KBC_HZ    10000
#define KBC_ADDR  0x1f
// added to a register's number to write it
#define KBC_WRITE 0x80
// longer than the controller takes to restart its I2C, which it does after 2.5 s without a
// transfer, as when a reset of the RP2350 caught it in the middle of one
#define PROBE_MS  3000

static struct i2c_bus *bus;
static unsigned version;

int kbc_read(uint8_t reg, uint8_t reply[2])
{
    if (!bus)
        return -ENXIO;
    return i2c_exchange(bus, KBC_ADDR, &reg, 1, reply, 2);
}

int kbc_write(uint8_t reg, uint8_t value)
{
    uint8_t out[2] = { reg | KBC_WRITE, value }, reply[2];

    if (!bus)
        return -ENXIO;
    // the controller answers a write as it does a read, and is left expecting to be read
    // if it is not
    return i2c_exchange(bus, KBC_ADDR, out, 2, reply, 2);
}

unsigned kbc_version(void)
{
    return version;
}

int kbc_power_off(void)
{
    uint8_t reply[2];
    int err = kbc_read(KBC_REG_POWER_OFF, reply);

    if (err)
        return err;
    // firmware that cannot do it has no such register and answers 0
    if (!reply[1])
        return -ENOTSUP;
    return kbc_write(KBC_REG_POWER_OFF, 1);
}

// The device's data is the number of the register that holds the brightness, 0 to 255.
static long light_read(struct file *f, void *buf, size_t n)
{
    uint8_t reply[2];
    char text[8];
    int err = kbc_read((uint8_t)(uintptr_t)f->data, reply);

    if (err)
        return err;
    snprintf(text, sizeof text, "%u\n", reply[1]);
    return dev_read_text(f, buf, n, text);
}

static long light_write(struct file *f, const void *buf, size_t n)
{
    char text[8];
    char *end;

    if (n >= sizeof text)
        return -EINVAL;
    memcpy(text, buf, n);
    text[n] = 0;

    long level = strtol(text, &end, 10);

    if (end == text || (*end && *end != '\n') || level < 0 || level > 255)
        return -EINVAL;

    int err = kbc_write((uint8_t)(uintptr_t)f->data, (uint8_t)level);

    return err ? err : (long)n;
}

// The charge as a percentage and whether the battery is being charged.
static long battery_read(struct file *f, void *buf, size_t n)
{
    uint8_t reply[2];
    char text[24];
    int err = kbc_read(KBC_REG_BATTERY, reply);

    if (err)
        return err;
    snprintf(text, sizeof text, "%u %s\n", reply[1] & 0x7f, (reply[1] & 0x80) ? "charging" : "discharging");
    return dev_read_text(f, buf, n, text);
}

static const struct file_ops light_ops = { .read = light_read, .write = light_write };
static const struct file_ops battery_ops = { .read = battery_read };

int kbc_init(void)
{
    uint8_t reply[2];

    bus = i2c_bus_init(1, KBC_SDA, KBC_SCL, KBC_HZ);
    if (!bus)
        return -ENXIO;

    uint64_t start = ktime_monotonic_us();
    int err;

    while ((err = kbc_read(KBC_REG_VERSION, reply)) && ktime_monotonic_us() - start < PROBE_MS * 1000ull)
        ksleep_ms(100);
    if (err) {
        bus = NULL;
        return err;
    }
    version = reply[1];
    kprintf("keyboard controller: firmware %u.%u\n", version >> 4, version & 15);

    err = dev_register("backlight", &light_ops, 0664, (void *)KBC_REG_BACKLIGHT);
    if (!err)
        err = dev_register("kbdlight", &light_ops, 0664, (void *)KBC_REG_KBDLIGHT);
    if (!err)
        err = dev_register("battery", &battery_ops, 0444, NULL);
    return err;
}
