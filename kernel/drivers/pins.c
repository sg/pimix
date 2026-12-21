#include "drivers/pins.h"

#include <errno.h>
#include <string.h>

#include "fs/procfs.h"
#include "hardware/gpio.h"

static const char *owners[PIN_COUNT];

// What each pin is wired to on the PicoCalc's mainboard and on the Pico board itself.
static const struct {
    unsigned char first, last;
    const char *owner;
} wired[] = {
    { 0, 1, "uart0" },      { 6, 7, "keyboard" },  { 8, 9, "uart1" },   { 10, 15, "lcd" },
    { 16, 19, "sd" },       { 20, 20, "ram0" },    { 22, 22, "sd" },    { 23, 25, "radio" },
    { 26, 27, "audio" },    { 29, 29, "radio" },   { 42, 42, "adc" },   { 43, 43, "adc" },
    { 45, 45, "boot key" }, { 47, 47, "psram" },
};

int pin_claim(unsigned pin, const char *owner)
{
    if (pin >= PIN_COUNT)
        return -EINVAL;
    if (owners[pin] && strcmp(owners[pin], owner) != 0)
        return -EBUSY;
    owners[pin] = owner;
    return 0;
}

int pins_claim(const unsigned char *pins, unsigned count, const char *owner)
{
    for (unsigned i = 0; i < count; i++) {
        if (pins[i] >= PIN_COUNT)
            return -EINVAL;
        if (owners[pins[i]] && strcmp(owners[pins[i]], owner) != 0)
            return -EBUSY;
    }
    for (unsigned i = 0; i < count; i++)
        owners[pins[i]] = owner;
    return 0;
}

void pin_release(unsigned pin, const char *owner)
{
    if (pin < PIN_COUNT && owners[pin] && strcmp(owners[pin], owner) == 0) {
        owners[pin] = NULL;
        // nothing reads a free pin, and on an A2 an input buffer left on holds a pin that was high
        // near 2 V against the pull-down (erratum E9)
        gpio_set_input_enabled(pin, false);
    }
}

void pins_release(const unsigned char *pins, unsigned count, const char *owner)
{
    for (unsigned i = 0; i < count; i++)
        pin_release(pins[i], owner);
}

const char *pin_owner(unsigned pin)
{
    return pin < PIN_COUNT ? owners[pin] : NULL;
}

static void show_pins(struct proc_text *t)
{
    for (unsigned pin = 0; pin < PIN_COUNT; pin++) {
        if (owners[pin])
            proc_printf(t, "%u %s\n", pin, owners[pin]);
    }
}

void pins_init(void)
{
    for (unsigned i = 0; i < sizeof wired / sizeof wired[0]; i++) {
        for (unsigned pin = wired[i].first; pin <= wired[i].last; pin++)
            owners[pin] = wired[i].owner;
    }
    proc_add("pins", show_pins);
}
