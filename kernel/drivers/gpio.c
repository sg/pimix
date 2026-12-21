#include "drivers/gpio.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "core/arch.h"
#include "core/irq.h"
#include "core/sched.h"
#include "core/uaccess.h"
#include "drivers/pins.h"
#include "fs/dev.h"
#include "fs/procfs.h"
#include "hardware/gpio.h"
#include "hardware/timer.h"
#include "pico/platform.h"
#include "pimix/abi.h"

// A pin is this driver's for as long as a program has it open or it is anything but a plain
// input: an output keeps its level, and a pull stays on, after the program that set it has
// ended. Writing "in" gives it back for another driver to take.

#define OWNER "gpio"

enum { MODE_IN, MODE_UP, MODE_DOWN, MODE_OUT };

struct gpio_pin {
    uint8_t number;
    uint8_t opens;
    uint8_t mode;
    // the edges, as PIMIX_GPIO_RISE and PIMIX_GPIO_FALL, seen since a wait last began
    volatile uint8_t events;
    struct waitq wait;
};

static struct gpio_pin pins[] = {
    { .number = 2 }, { .number = 3 }, { .number = 4 }, { .number = 5 }, { .number = 21 }, { .number = 28 },
};
#define PINS (sizeof pins / sizeof pins[0])

// On the first RP2350s (A2) an input whose pull-down is on is held near 2 V by the pad itself
// while its input buffer is enabled, so for those the buffer is on only while the pin is read.
static int weak_pull_down;

static int in_use(const struct gpio_pin *p)
{
    return p->opens || p->mode != MODE_IN;
}

static int buffer_kept_off(const struct gpio_pin *p)
{
    return weak_pull_down && p->mode == MODE_DOWN;
}

static int level(const struct gpio_pin *p)
{
    int value;

    if (!buffer_kept_off(p))
        return gpio_get(p->number);
    gpio_set_input_enabled(p->number, true);
    // the pin's level takes a few cycles of the clock to come through the buffer
    busy_wait_us_32(2);
    value = gpio_get(p->number);
    gpio_set_input_enabled(p->number, false);
    return value;
}

static void set_mode(struct gpio_pin *p, int mode)
{
    unsigned pin = p->number;

    p->mode = (uint8_t)mode;
    gpio_set_dir(pin, mode == MODE_OUT);
    gpio_set_pulls(pin, mode == MODE_UP, mode == MODE_DOWN);
    gpio_set_input_enabled(pin, !buffer_kept_off(p));
}

static void (*other_pins)(void);

void gpio_other_pins(void (*handler)(void))
{
    other_pins = handler;
}

static void interrupt(void *arg)
{
    (void)arg;
    if (other_pins)
        other_pins();
    for (unsigned i = 0; i < PINS; i++) {
        struct gpio_pin *p = &pins[i];
        uint32_t events = gpio_get_irq_event_mask(p->number) & (GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL);

        if (!events)
            continue;
        gpio_acknowledge_irq(p->number, events);
        p->events |= (uint8_t)(((events & GPIO_IRQ_EDGE_RISE) ? PIMIX_GPIO_RISE : 0) |
                               ((events & GPIO_IRQ_EDGE_FALL) ? PIMIX_GPIO_FALL : 0));
        waitq_wake_all(&p->wait);
    }
}

static int gpio_open(struct file *f)
{
    struct gpio_pin *p = f->data;

    if (!in_use(p)) {
        int err = pin_claim(p->number, OWNER);

        if (err)
            return err;
        gpio_init(p->number);
        set_mode(p, MODE_IN);
        gpio_set_irq_enabled(p->number, GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL, true);
    }
    p->opens++;
    return 0;
}

static void gpio_close(struct file *f)
{
    struct gpio_pin *p = f->data;

    p->opens--;
    if (!in_use(p)) {
        gpio_set_irq_enabled(p->number, GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL, false);
        gpio_deinit(p->number);
        pin_release(p->number, OWNER);
    }
}

static long gpio_read(struct file *f, void *buf, size_t n)
{
    // only a read that starts the line looks at the pin, so that the line is of one moment
    return dev_read_text(f, buf, n, f->offset ? "?\n" : level(f->data) ? "1\n" : "0\n");
}

static long gpio_write(struct file *f, const void *buf, size_t n)
{
    struct gpio_pin *p = f->data;
    char word[8];
    size_t len = n;

    while (len && (((const char *)buf)[len - 1] == '\n' || ((const char *)buf)[len - 1] == ' '))
        len--;
    if (!len || len >= sizeof word)
        return -EINVAL;
    memcpy(word, buf, len);
    word[len] = 0;

    if (strcmp(word, "in") == 0) {
        set_mode(p, MODE_IN);
    } else if (strcmp(word, "up") == 0) {
        set_mode(p, MODE_UP);
    } else if (strcmp(word, "down") == 0) {
        set_mode(p, MODE_DOWN);
    } else if (strcmp(word, "out") == 0) {
        set_mode(p, MODE_OUT);
    } else if (strcmp(word, "0") == 0 || strcmp(word, "1") == 0) {
        // the level is set first, so that the pin never drives the other one
        gpio_put(p->number, word[0] == '1');
        set_mode(p, MODE_OUT);
    } else {
        return -EINVAL;
    }
    return (long)n;
}

// Waits for the pin to change in one of the ways asked for, counting from the call.
static int wait_for_edge(struct gpio_pin *p, struct pimix_gpio_wait *w)
{
    uint32_t want = w->edges & (PIMIX_GPIO_RISE | PIMIX_GPIO_FALL);
    uint32_t start = sched_ticks(), limit = w->timeout_ms ? MS_TO_TICKS(w->timeout_ms) : 0;
    int before = level(p), err = 0;

    if (!want)
        return -EINVAL;
    uint32_t state = irq_save();
    p->events = 0;
    while (!err && !(p->events & want)) {
        uint32_t gone = sched_ticks() - start, sleep = 0;

        if (limit) {
            if (gone >= limit) {
                err = -ETIMEDOUT;
                break;
            }
            sleep = limit - gone;
        }
        // with the buffer off no edge is seen, and the pin is looked at on every tick instead
        if (buffer_kept_off(p))
            sleep = 1;
        err = waitq_sleep_signal(&p->wait, sleep);
        if (buffer_kept_off(p)) {
            int now = level(p);

            if (now != before)
                p->events |= now ? PIMIX_GPIO_RISE : PIMIX_GPIO_FALL;
            before = now;
            if (err == -ETIMEDOUT)
                err = 0;
        }
    }
    irq_restore(state);
    w->level = (uint32_t)level(p);
    return err;
}

static int gpio_ioctl(struct file *f, unsigned long request, void *arg)
{
    if (request != PIMIX_GPIOWAIT)
        return -ENOTTY;
    if (!user_writable(arg, sizeof(struct pimix_gpio_wait)))
        return -EFAULT;
    return wait_for_edge(f->data, arg);
}

static const struct file_ops gpio_ops = {
    .open = gpio_open,
    .close = gpio_close,
    .read = gpio_read,
    .write = gpio_write,
    .ioctl = gpio_ioctl,
};

// A line for each pin of the header: what it is set to and its level, or who else has it.
static void show(struct proc_text *t)
{
    static const char *const modes[] = { "in", "up", "down", "out" };

    for (unsigned i = 0; i < PINS; i++) {
        const struct gpio_pin *p = &pins[i];
        const char *owner = pin_owner(p->number);

        if (in_use(p))
            proc_printf(t, "%u %s %d\n", p->number, modes[p->mode], level(p));
        else
            proc_printf(t, "%u %s\n", p->number, owner ? owner : "free");
    }
}

int gpio_dev_init(void)
{
    int err = irq_attach(IO_IRQ_BANK0, interrupt, NULL, OWNER);

    proc_add("gpio", show);

    weak_pull_down = rp2350_chip_version() == 2;
    for (unsigned i = 0; i < PINS && !err; i++) {
        char name[12];

        pins[i].wait = (struct waitq)WAITQ_INIT(pins[i].wait);
        snprintf(name, sizeof name, "gpio/%u", pins[i].number);
        err = dev_register(name, &gpio_ops, 0666, &pins[i]);
    }
    return err;
}
