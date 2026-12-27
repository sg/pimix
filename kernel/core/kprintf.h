#ifndef PIMIX_CORE_KPRINTF_H
#define PIMIX_CORE_KPRINTF_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "board.h"

// Kernel messages, cut short at 255 characters and with no floating-point conversions, go into
// a buffer that keeps the most recent KLOG_SIZE bytes; the console sends them from there
// without kprintf() waiting, so kprintf() can be called anywhere, and skips the oldest when it
// falls a whole buffer behind.
#define KLOG_SIZE BOARD_LOG

void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void kvprintf(const char *fmt, va_list ap);
// For what whoever is at the console has to know at once: it is shown there even while other
// messages are kept off it.
void kprintf_alert(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// The same for a failure that can come again and again: the console gets it at most every ten seconds, and
// the log each time. *shown is the caller's, one for each kind of failure, and 0 at first.
void kprintf_failure(uint32_t *shown, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
// Text for the console alone, such as a change of colour.
void kprintf_console(const char *text);
// Whether messages from now on are shown on the console, as they are at first, or only logged. Those of a
// machine that is about to stop are shown all the same.
void klog_to_console(int on);
// Prints the message and a backtrace, then stops the machine with interrupts disabled.
void kpanic(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
// From now on every message is on its way out of the UART before kprintf() returns, for code
// that is about to stop the machine.
void kprintf_wait(void);

// The next byte of the log for the console driver, which calls this with interrupts disabled,
// or -1 if it has had them all.
int klog_console_getc(void);
// The same for a console that keeps count of where it is, as klog_read() does.
size_t klog_console_read(uint32_t *pos, char *buf, size_t n);

// Has fn called whenever something has been added to the log, which may be from an interrupt
// handler or with interrupts disabled, for up to KLOG_LISTENERS of them. With now set the
// machine is about to stop, and what is to be shown must be before fn returns.
#define KLOG_LISTENERS 2
void klog_listen(void (*fn)(int now));
// Copies up to n bytes of the log from *pos, a count of all the bytes ever logged that starts
// at 0, moving *pos past them and first past anything the buffer no longer holds.
size_t klog_read(uint32_t *pos, char *buf, size_t n);
// The count at which the log ends now.
uint32_t klog_end(void);

#endif
