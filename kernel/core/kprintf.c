#include "core/kprintf.h"

#include <stdio.h>
#include <string.h>

#include "core/arch.h"
#include "core/fault.h"
#include "drivers/uart.h"
#include "hardware/timer.h"

_Static_assert((KLOG_SIZE & (KLOG_SIZE - 1)) == 0, "KLOG_SIZE must be a power of two");

// in seconds, on the console
#define FAILURES_APART 10

// who is to have a message
enum { LOG = 1, CONSOLE = 2 };

static char log_buf[KLOG_SIZE];
// the same for each byte of the log, two bits each
static uint8_t readers[KLOG_SIZE / 4];
// counts of all the bytes ever logged, and of those the console has taken
static uint32_t log_end, console_pos;
static int waiting, logged_only;

static void (*listeners[KLOG_LISTENERS])(int now);

static void klog_write(const char *s, size_t n, unsigned who)
{
    uint32_t state = irq_save();

    for (size_t i = 0; i < n; i++, log_end++) {
        uint32_t at = log_end & (KLOG_SIZE - 1), shift = at % 4 * 2;

        log_buf[at] = s[i];
        readers[at / 4] = (uint8_t)((readers[at / 4] & ~(3u << shift)) | who << shift);
    }
    irq_restore(state);
}

// The next byte from *pos on that is for `who`, or -1; interrupts must be disabled.
static int next_for(unsigned who, uint32_t *pos)
{
    if (log_end - *pos > KLOG_SIZE)
        *pos = log_end - KLOG_SIZE;
    while (*pos != log_end) {
        uint32_t at = (*pos)++ & (KLOG_SIZE - 1);

        if (readers[at / 4] >> at % 4 * 2 & who)
            return (unsigned char)log_buf[at];
    }
    return -1;
}

int klog_console_getc(void)
{
    return next_for(CONSOLE, &console_pos);
}

void klog_to_console(int on)
{
    logged_only = !on;
}

void kprintf_wait(void)
{
    waiting = 1;
}

uint32_t klog_end(void)
{
    return log_end;
}

static size_t read_for(unsigned who, uint32_t *pos, char *buf, size_t n)
{
    uint32_t state = irq_save();
    size_t copied = 0;
    int c;

    while (copied < n && (c = next_for(who, pos)) >= 0)
        buf[copied++] = (char)c;
    irq_restore(state);
    return copied;
}

size_t klog_read(uint32_t *pos, char *buf, size_t n)
{
    return read_for(LOG, pos, buf, n);
}

size_t klog_console_read(uint32_t *pos, char *buf, size_t n)
{
    return read_for(CONSOLE, pos, buf, n);
}

static void add(const char *s, size_t n, unsigned who)
{
    klog_write(s, n, who);
    if (waiting)
        uart_console_flush();
    else
        uart_console_kick();
    for (unsigned i = 0; i < KLOG_LISTENERS && listeners[i]; i++)
        listeners[i](waiting);
}

static void format(unsigned who, const char *fmt, va_list ap)
{
    char buf[256];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);

    if (n < 0)
        return;
    add(buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1, who);
}

void kvprintf(const char *fmt, va_list ap)
{
    format(logged_only && !waiting ? LOG : LOG | CONSOLE, fmt, ap);
}

void kprintf_alert(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    format(LOG | CONSOLE, fmt, ap);
    va_end(ap);
}

void kprintf_failure(uint32_t *shown, const char *fmt, ...)
{
    uint32_t now = (uint32_t)(time_us_64() / 1000000) + 1;
    int due = !*shown || now - *shown >= FAILURES_APART;
    va_list ap;

    if (due)
        *shown = now;
    va_start(ap, fmt);
    format(due || waiting || !logged_only ? LOG | CONSOLE : LOG, fmt, ap);
    va_end(ap);
}

void kprintf_console(const char *text)
{
    add(text, strlen(text), CONSOLE);
}

void klog_listen(void (*fn)(int now))
{
    unsigned i = 0;

    while (listeners[i])
        i++;
    listeners[i] = fn;
}

void kprintf(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
}

void kpanic(const char *fmt, ...)
{
    static int panicking;
    va_list ap;

    (void)irq_save();
    kprintf_wait();
    // a second panic while the first is being reported would otherwise go round for ever
    if (!panicking++) {
        kprintf("panic: ");
        va_start(ap, fmt);
        kvprintf(fmt, ap);
        va_end(ap);
        kprintf("\n");
        backtrace_print((uint32_t)__builtin_frame_address(0));
    }
    for (;;)
        __wfi();
}
