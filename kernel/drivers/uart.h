#ifndef PIMIX_DRIVERS_UART_H
#define PIMIX_DRIVERS_UART_H

#include <stdint.h>

// The console on UART0, which the PicoCalc brings out on its USB-C port, sends what is in the
// kernel log (core/kprintf.h) from its transmit interrupt.
void uart_console_init(void);

// Starts sending if there is something new in the log, and returns at once.
void uart_console_kick(void);

// Sends everything in the log before returning, without using interrupts, for a machine that is
// about to stop.
void uart_console_flush(void);

// Sends a string at once, in the middle of whatever else is being sent.
void uart_console_note(const char *s);

// A second user of the same UART, which the terminal in uart_tty.c is: its functions are
// called with interrupts disabled, and from the interrupt handler.
struct uart_client {
    // The next byte to send when the log has no more, or -1.
    int (*next)(void);
    // Everything has been handed to the UART.
    void (*sent)(void);
    void (*received)(uint8_t c);
};
void uart_console_attach(const struct uart_client *client);
// Whether the UART still holds bytes it has yet to send.
int uart_console_sending(void);

#define UART_SPEED_MIN 300u
#define UART_SPEED_MAX 1000000u
// Changes the speed the console UART was started at, 115200 bits a second; -EINVAL for one
// outside the two limits.
int uart_console_set_speed(unsigned bits_per_second);

struct tty;
// Adds /dev/ttyS1: UART1 on pins 4 (transmit) and 5 (receive) of the header, which it has
// only while a program has the device open.
int uart1_init(void);
// Makes the console UART a terminal as well: what it receives is the terminal's input, and
// what programs write to the terminal is sent between the kernel's messages.
struct tty *uart_tty_init(void);

#endif
