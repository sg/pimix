#ifndef PIMIX_TTY_TTY_H
#define PIMIX_TTY_TTY_H

#include <stddef.h>
#include <stdint.h>

#include "core/sched.h"
#include "pimix/abi.h"

// A terminal: what stands between a device that sends and receives characters (a UART, or the
// keyboard and screen) and the programs that read and write it. Input is edited a line at a
// time and echoed, unless a program has asked for it as it comes; newlines in output become
// carriage return and newline.

#define TTY_INPUT_SIZE 1024

struct tty;

// What a device gives a terminal to send with. All three are called with interrupts disabled.
struct tty_driver {
    // How many more bytes put() can take.
    size_t (*room)(struct tty *tty);
    // Queues one byte to be sent; only called when there is room.
    void (*put)(struct tty *tty, uint8_t c);
    // Starts sending what has been queued.
    void (*start)(struct tty *tty);
    // Whether anything queued has yet to leave the device.
    int (*busy)(struct tty *tty);
    // Throws away what has been queued and not sent.
    void (*discard)(struct tty *tty);
};

struct tty {
    const struct tty_driver *driver;
    void *driver_data;
    struct pimix_termios termios;
    struct pimix_winsize winsize;
    // received bytes that no program has read, oldest at head
    uint8_t input[TTY_INPUT_SIZE];
    uint16_t head;
    uint16_t count;
    // how many of them are in finished lines, which is what a read of whole lines may take
    uint16_t finished;
    // set by the stop character and cleared by the start character; the device sends nothing
    // of what programs wrote while it is set
    uint8_t stopped;
    struct waitq read_wait;
    struct waitq write_wait;
};

void tty_init(struct tty *tty, const struct tty_driver *driver, void *driver_data);
// Makes the terminal a device under /dev.
int tty_register(struct tty *tty, const char *name);

// For the device: a byte has been received. May be called from an interrupt handler.
void tty_input(struct tty *tty, uint8_t c);
// For the device: there is room for output again. May be called from an interrupt handler.
void tty_output_ready(struct tty *tty);

// What the device files do, with kernel addresses; nonblock makes them return -EAGAIN where
// they would wait.
long tty_read(struct tty *tty, void *buf, size_t n, int nonblock);
long tty_write(struct tty *tty, const void *buf, size_t n, int nonblock);
int tty_ioctl(struct tty *tty, unsigned long request, void *arg);

#endif
