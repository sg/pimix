#ifndef PIMIX_DRIVERS_UART_H
#define PIMIX_DRIVERS_UART_H

// The console on UART0, which the PicoCalc brings out on its USB-C port, sends what is in the
// kernel log (core/kprintf.h) from its transmit interrupt.
void uart_console_init(void);

// Starts sending if there is something new in the log, and returns at once.
void uart_console_kick(void);

// Sends everything in the log before returning, without using interrupts, for a machine that is
// about to stop.
void uart_console_flush(void);

#endif
