#include "drivers/chipdev.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "core/kprintf.h"
#include "core/ktime.h"
#include "fs/dev.h"
#include "hardware/gpio.h"
#include "hardware/watchdog.h"
#include "pico/rand.h"

// Random numbers come from the SDK's generator, which is seeded from the chip's hardware
// source of them and has more from it mixed in at every call.
static long random_read(struct file *f, void *buf, size_t n)
{
    uint8_t *out = buf;

    (void)f;
    for (size_t done = 0; done < n;) {
        uint64_t value = get_rand_64();
        size_t part = n - done < sizeof value ? n - done : sizeof value;

        memcpy(out + done, &value, part);
        done += part;
    }
    return (long)n;
}

static long random_write(struct file *f, const void *buf, size_t n)
{
    (void)f;
    (void)buf;
    return (long)n;
}

// The clock as seconds since 1970, to be read and to be set.
static long rtc_read(struct file *f, void *buf, size_t n)
{
    char text[24];

    snprintf(text, sizeof text, "%lld\n", (long long)ktime_seconds());
    return dev_read_text(f, buf, n, text);
}

static long rtc_write(struct file *f, const void *buf, size_t n)
{
    char text[24];
    char *end;

    (void)f;
    if (n >= sizeof text)
        return -EINVAL;
    memcpy(text, buf, n);
    text[n] = 0;

    long long seconds = strtoll(text, &end, 10);

    if (end == text || (*end && *end != '\n') || seconds < 0)
        return -EINVAL;
    ktime_set((uint64_t)seconds * 1000000);
    return (long)n;
}

// The watchdog restarts the machine unless something is written to it every few seconds,
// from the first write on. Closing it after a V has been written stops it again; closing
// it any other way leaves it running, since the program that had it open may have died.
#define WATCHDOG_MS 8000

static int watchdog_running;
static int watchdog_let_go;

static long wdt_write(struct file *f, const void *buf, size_t n)
{
    (void)f;
    if (!n)
        return 0;
    if (!watchdog_running) {
        watchdog_enable(WATCHDOG_MS, true);
        watchdog_running = 1;
    }
    watchdog_update();
    watchdog_let_go = ((const char *)buf)[n - 1] == 'V' || (n > 1 && ((const char *)buf)[n - 2] == 'V');
    return (long)n;
}

static void wdt_close(struct file *f)
{
    (void)f;
    if (!watchdog_running)
        return;
    if (watchdog_let_go) {
        watchdog_disable();
        watchdog_running = 0;
    } else {
        kprintf_alert("watchdog: closed while running; the machine restarts in %u seconds unless it is written to\n",
                WATCHDOG_MS / 1000);
    }
}

#ifdef BOARD_BUTTON_PIN
// The button on the processor's board, which is an ordinary switch to ground once the system
// has started: 1 while it is held down.
static long button_read(struct file *f, void *buf, size_t n)
{
    return dev_read_text(f, buf, n, f->offset ? "?\n" : gpio_get(BOARD_BUTTON_PIN) ? "0\n" : "1\n");
}

static const struct file_ops button_ops = { .read = button_read };
#endif

static const struct file_ops random_ops = { .read = random_read, .write = random_write };
static const struct file_ops rtc_ops = { .read = rtc_read, .write = rtc_write };
static const struct file_ops wdt_ops = { .write = wdt_write, .close = wdt_close };

int chipdev_init(void)
{
    int err = dev_register("random", &random_ops, 0666, NULL);

    if (!err)
        err = dev_register("urandom", &random_ops, 0666, NULL);
    if (!err)
        err = dev_register("rtc", &rtc_ops, 0644, NULL);
    if (!err)
        err = dev_register("watchdog", &wdt_ops, 0600, NULL);
#ifdef BOARD_BUTTON_PIN
    gpio_init(BOARD_BUTTON_PIN);
    gpio_pull_up(BOARD_BUTTON_PIN);
    if (!err)
        err = dev_register("button", &button_ops, 0444, NULL);
#endif
    return err;
}
