#include "core/kprintf.h"

#include <stdio.h>

#include "core/arch.h"
#include "core/fault.h"
#include "drivers/uart.h"

_Static_assert((KLOG_SIZE & (KLOG_SIZE - 1)) == 0, "KLOG_SIZE must be a power of two");

static char log_buf[KLOG_SIZE];
// counts of all the bytes ever logged, and of those the console has taken
static uint32_t log_end, console_pos;
static int waiting;

static void (*listeners[KLOG_LISTENERS])(int now);

static void klog_write(const char *s, size_t n)
{
    uint32_t state = irq_save();

    for (size_t i = 0; i < n; i++)
        log_buf[log_end++ & (KLOG_SIZE - 1)] = s[i];
    irq_restore(state);
}

int klog_console_getc(void)
{
    if (log_end - console_pos > KLOG_SIZE)
        console_pos = log_end - KLOG_SIZE;
    if (console_pos == log_end)
        return -1;
    return (unsigned char)log_buf[console_pos++ & (KLOG_SIZE - 1)];
}

void kprintf_wait(void)
{
    waiting = 1;
}

uint32_t klog_end(void)
{
    return log_end;
}

size_t klog_read(uint32_t *pos, char *buf, size_t n)
{
    uint32_t state = irq_save();
    size_t copied = 0;

    if (log_end - *pos > KLOG_SIZE)
        *pos = log_end - KLOG_SIZE;
    while (copied < n && *pos != log_end)
        buf[copied++] = log_buf[(*pos)++ & (KLOG_SIZE - 1)];
    irq_restore(state);
    return copied;
}

void kvprintf(const char *fmt, va_list ap)
{
    char buf[256];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);

    if (n < 0)
        return;
    if ((size_t)n >= sizeof buf)
        n = sizeof buf - 1;
    klog_write(buf, (size_t)n);
    if (waiting)
        uart_console_flush();
    else
        uart_console_kick();
    for (unsigned i = 0; i < KLOG_LISTENERS && listeners[i]; i++)
        listeners[i](waiting);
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
