#include "tty/pty.h"
#include <errno.h>
#include <string.h>
#include "core/arch.h"
#include "core/sched.h"
#include "core/uaccess.h"
#include "fs/dev.h"
#include "fs/poll.h"
#include "fs/vfs.h"
#include "pimix/abi.h"
#include "tty/tty.h"

#define PTY_COUNT 4
#define OUT_SIZE  1024
// A write to the master stops this far short of filling the terminal's input, so that what
// the terminal adds to it by itself still fits.
#define INPUT_SPARE 16

struct pty {
    struct tty tty;
    // what programs on the terminal have written and the master has not read
    uint8_t out[OUT_SIZE];
    uint16_t head;
    uint16_t used;
    uint8_t index;
    uint8_t master_open;
    // a program has had the terminal open since the master was opened
    uint8_t used_by_program;
    struct waitq master_wait;
};

static struct pty ptys[PTY_COUNT];

static size_t slave_room(struct tty *tty)
{
    struct pty *p = tty->driver_data;

    // with nobody to read it, what is written is thrown away
    return p->master_open ? OUT_SIZE - p->used : OUT_SIZE;
}

static void slave_put(struct tty *tty, uint8_t c)
{
    struct pty *p = tty->driver_data;

    if (p->master_open && p->used < OUT_SIZE)
        p->out[(p->head + p->used++) % OUT_SIZE] = c;
}

static void slave_start(struct tty *tty)
{
    struct pty *p = tty->driver_data;

    waitq_wake_all(&p->master_wait);
    poll_notify();
}

static int slave_busy(struct tty *tty)
{
    struct pty *p = tty->driver_data;

    return p->master_open && p->used;
}

static void slave_discard(struct tty *tty)
{
    struct pty *p = tty->driver_data;

    p->used = 0;
}

static int slave_open(struct tty *tty)
{
    struct pty *p = tty->driver_data;

    if (!p->master_open)
        return -EIO;
    p->used_by_program = 1;
    return 0;
}

static void slave_close(struct tty *tty)
{
    struct pty *p = tty->driver_data;

    // the master's reader learns that the last program has gone
    waitq_wake_all(&p->master_wait);
    poll_notify();
}

static const struct tty_driver slave_driver = {
    .room = slave_room,
    .put = slave_put,
    .start = slave_start,
    .busy = slave_busy,
    .discard = slave_discard,
    .open = slave_open,
    .close = slave_close,
};

static int master_open(struct file *f)
{
    for (unsigned i = 0; i < PTY_COUNT; i++) {
        struct pty *p = &ptys[i];

        // one that a program of an earlier use still has open is not free yet
        if (p->master_open || p->tty.opens)
            continue;

        char name[sizeof p->tty.name];

        memcpy(name, p->tty.name, sizeof name);
        // its last user may have had it, and must not be able to read what the next one types
        int err = dev_give(name);

        if (err)
            return err;
        tty_init(&p->tty, &slave_driver, p);
        memcpy(p->tty.name, name, sizeof name);
        p->head = p->used = 0;
        p->used_by_program = 0;
        p->master_open = 1;
        f->data = p;
        return 0;
    }
    return -ENOSPC;
}

static void master_close(struct file *f)
{
    struct pty *p = f->data;

    p->master_open = 0;
    p->used = 0;
    tty_hangup(&p->tty);
}

// Whether every program that had the terminal open has closed it.
static int deserted(const struct pty *p)
{
    return p->used_by_program && !p->tty.opens;
}

static long master_read(struct file *f, void *buf, size_t n)
{
    struct pty *p = f->data;
    uint8_t *out = buf;
    size_t got = 0;
    uint32_t state = irq_save();

    while (!p->used) {
        int woken;

        if (deserted(p)) {
            irq_restore(state);
            return 0;
        }
        if (f->flags & PIMIX_O_NONBLOCK) {
            irq_restore(state);
            return -EAGAIN;
        }
        woken = waitq_sleep_signal(&p->master_wait, 0);
        if (woken == -EINTR) {
            irq_restore(state);
            return -EINTR;
        }
    }
    while (got < n && p->used) {
        out[got++] = p->out[p->head];
        p->head = (uint16_t)((p->head + 1) % OUT_SIZE);
        p->used--;
    }
    irq_restore(state);
    tty_output_ready(&p->tty);
    return (long)got;
}

static size_t input_room(const struct pty *p)
{
    return p->tty.count + INPUT_SPARE < TTY_INPUT_SIZE ? TTY_INPUT_SIZE - INPUT_SPARE - p->tty.count : 0;
}

static long master_write(struct file *f, const void *buf, size_t n)
{
    struct pty *p = f->data;
    const uint8_t *in = buf;
    size_t done = 0;

    while (done < n) {
        uint32_t state = irq_save();
        size_t room = input_room(p);
        int woken = 0;

        // the terminal's reader says when it has taken some only to poll(), so a full
        // terminal is looked at again every tick
        if (!room && !(f->flags & PIMIX_O_NONBLOCK))
            woken = waitq_sleep_signal(&p->master_wait, 1);
        irq_restore(state);
        if (!room) {
            if (f->flags & PIMIX_O_NONBLOCK)
                return done ? (long)done : -EAGAIN;
            if (woken == -EINTR)
                return done ? (long)done : -EINTR;
            continue;
        }
        while (room-- && done < n)
            tty_input(&p->tty, in[done++]);
    }
    return (long)done;
}

static int master_ioctl(struct file *f, unsigned long request, void *arg)
{
    struct pty *p = f->data;

    if (request == PIMIX_TIOCGPTN) {
        if (!user_writable(arg, sizeof(uint32_t)))
            return -EFAULT;
        *(uint32_t *)arg = p->index;
        return 0;
    }
    return tty_ioctl(&p->tty, request, arg);
}

static unsigned master_poll(struct file *f)
{
    const struct pty *p = f->data;

    return (p->used ? PIMIX_POLLIN : 0) | (input_room(p) ? PIMIX_POLLOUT : 0) | (deserted(p) ? PIMIX_POLLHUP : 0);
}

static const struct file_ops master_ops = {
    .open = master_open,
    .close = master_close,
    .read = master_read,
    .write = master_write,
    .ioctl = master_ioctl,
    .poll = master_poll,
};

int pty_init(void)
{
    int err = dev_register("ptmx", &master_ops, 0666, NULL);

    for (unsigned i = 0; i < PTY_COUNT && !err; i++) {
        char name[8] = "pts/0";

        name[4] = (char)('0' + i);
        ptys[i].index = (uint8_t)i;
        list_init(&ptys[i].master_wait.tasks);
        tty_init(&ptys[i].tty, &slave_driver, &ptys[i]);
        err = tty_register(&ptys[i].tty, name);
    }
    return err;
}
