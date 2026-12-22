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

// What a device gives a terminal to send with. All but ioctl are called with interrupts disabled.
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
    // A request that only this kind of terminal has, made by a task with interrupts enabled;
    // -ENOTTY for any it does not know. May be NULL.
    int (*ioctl)(struct tty *tty, unsigned long request, void *arg);
    // The first program is opening the device, which an error refuses, and the last has
    // closed it; both are called by a task. May be NULL.
    int (*open)(struct tty *tty);
    void (*close)(struct tty *tty);
    // The speed in the terminal's settings has changed and is to be taken up; an error puts
    // the old one back. May be NULL for a terminal that has no speed.
    int (*configure)(struct tty *tty);
    // Whether the terminal is the one on the screen. NULL for one that is on no screen.
    int (*shown)(struct tty *tty);
};

struct tty {
    // what its device is called in /dev
    char name[8];
    // how many times the device itself is open
    uint16_t opens;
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
    // whatever was at the other end has gone: reads find the end of the file, and writes fail
    uint8_t hung_up;
    // the session the terminal controls and the process group in its foreground, which is
    // sent the signals its keys make; 0 if there is none
    int session;
    int pgrp;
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
// For the device: whatever was at the other end has gone. The programs in the terminal's
// foreground and the one that leads its session are sent SIGHUP. Called by a task.
void tty_hangup(struct tty *tty);
// What poll() is to say of the terminal now; called with interrupts off.
unsigned tty_poll(struct tty *tty);

struct file;

// The terminal a file is open on, or NULL if it is something else.
struct tty *tty_of_file(const struct file *f);
// The same for one of the calling process's descriptors.
struct tty *tty_of_fd(int fd);
// Makes /dev/tty, which is whichever terminal controls the process that opens it.
int tty_register_controlling(void);
// Makes /dev/console: what is written to it goes to both terminals, the second of which may
// be NULL, and what is read from it comes from the first.
int tty_register_console(struct tty *first, struct tty *second);
// Gives the terminal a new size and tells the programs in its foreground.
void tty_resize(struct tty *tty, unsigned rows, unsigned cols);

// What ties terminals to sessions and process groups; tty.c calls these and job.c has them.
//
// Sends a signal to the terminal's foreground group; this one may be called from an
// interrupt handler.
void tty_job_signal(struct tty *tty, int sig);
// Called before a process reads from a terminal, with SIGTTIN, or writes to one that stops
// output from the background, with SIGTTOU. Returns 0 if it may go on; otherwise the process's
// group has been sent the signal and this is the error to return.
int tty_job_check(struct tty *tty, int sig);
// A terminal becomes the controlling terminal of a session's leader that opens it and has
// none, unless flags has O_NOCTTY.
void tty_job_open(struct tty *tty, uint32_t flags);
// The requests that are about sessions and groups; -ENOTTY for any other.
int tty_job_ioctl(struct tty *tty, unsigned long request, void *arg);
// The calling process's controlling terminal, or NULL.
struct tty *tty_job_controlling(void);

#endif
