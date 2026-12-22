#include "tty/tty.h"

#include <errno.h>
#include <string.h>

#include "core/arch.h"
#include "core/signal.h"
#include "core/uaccess.h"
#include "fs/dev.h"
#include "fs/poll.h"

#define CTRL(c) ((c) & 0x1f)
#define DEL     0x7f

// The input queue and the settings are changed by tty_input() from an interrupt handler, so
// everything that touches them does so with interrupts disabled.

void tty_init(struct tty *tty, const struct tty_driver *driver, void *driver_data)
{
    memset(tty, 0, sizeof *tty);
    tty->driver = driver;
    tty->driver_data = driver_data;
    list_init(&tty->read_wait.tasks);
    list_init(&tty->write_wait.tasks);

    tty->termios.iflag = PIMIX_ICRNL | PIMIX_IXON;
    tty->termios.oflag = PIMIX_OPOST | PIMIX_ONLCR;
    tty->termios.cflag = PIMIX_CS8 | PIMIX_CREAD | PIMIX_CLOCAL;
    tty->termios.lflag = PIMIX_ECHO | PIMIX_ECHOE | PIMIX_ECHOK | PIMIX_ICANON | PIMIX_IEXTEN | PIMIX_ISIG;
    tty->termios.cc[PIMIX_VEOF] = CTRL('D');
    tty->termios.cc[PIMIX_VERASE] = DEL;
    tty->termios.cc[PIMIX_VINTR] = CTRL('C');
    tty->termios.cc[PIMIX_VKILL] = CTRL('U');
    tty->termios.cc[PIMIX_VMIN] = 1;
    tty->termios.cc[PIMIX_VQUIT] = CTRL('\\');
    tty->termios.cc[PIMIX_VSTART] = CTRL('Q');
    tty->termios.cc[PIMIX_VSTOP] = CTRL('S');
    tty->termios.cc[PIMIX_VSUSP] = CTRL('Z');
    tty->termios.ispeed = tty->termios.ospeed = 115200;
    tty->winsize.row = 24;
    tty->winsize.col = 80;
}

// Whether c is the character set for one of the special functions; 0 means none is set.
static int is_cc(const struct tty *tty, uint8_t c, unsigned which)
{
    return c != 0 && c == tty->termios.cc[which];
}

// A control character is shown as ^ and a letter, which takes two columns.
static int is_control(uint8_t c)
{
    return (c < 0x20 && c != '\t' && c != '\n') || c == DEL;
}

// Sends bytes if the device has room for all of them, so that an echo is never cut in two.
static void emit(struct tty *tty, const char *bytes, size_t n)
{
    if (tty->driver->room(tty) < n)
        return;
    for (size_t i = 0; i < n; i++)
        tty->driver->put(tty, (uint8_t)bytes[i]);
    tty->driver->start(tty);
}

static void echo(struct tty *tty, uint8_t c)
{
    char out[2] = { (char)c, 0 };

    if (c == '\n' && (tty->termios.oflag & PIMIX_OPOST) && (tty->termios.oflag & PIMIX_ONLCR)) {
        emit(tty, "\r\n", 2);
    } else if (is_control(c) && (tty->termios.lflag & PIMIX_ICANON)) {
        out[0] = '^';
        out[1] = (char)(c ^ 0x40);
        emit(tty, out, 2);
    } else {
        emit(tty, out, 1);
    }
}

static uint8_t *slot(struct tty *tty, unsigned index)
{
    return &tty->input[(tty->head + index) % TTY_INPUT_SIZE];
}

// Takes back the last character of the line being typed; returns 0 if there is none.
static int erase(struct tty *tty)
{
    if (tty->count == tty->finished)
        return 0;

    uint8_t c = *slot(tty, --tty->count);
    if (tty->termios.lflag & PIMIX_ECHO) {
        if (!(tty->termios.lflag & PIMIX_ECHOE))
            echo(tty, tty->termios.cc[PIMIX_VERASE]);
        else if (is_control(c))
            emit(tty, "\b\b  \b\b", 6);
        else
            emit(tty, "\b \b", 3);
    }
    return 1;
}

void tty_input(struct tty *tty, uint8_t c)
{
    const struct pimix_termios *t = &tty->termios;
    uint32_t state = irq_save();

    if (t->iflag & PIMIX_ISTRIP)
        c &= 0x7f;
    if (t->iflag & PIMIX_IXON) {
        if (is_cc(tty, c, PIMIX_VSTOP)) {
            tty->stopped = 1;
            goto out;
        }
        if (is_cc(tty, c, PIMIX_VSTART)) {
            tty->stopped = 0;
            tty->driver->start(tty);
            goto out;
        }
    }
    if (c == '\r') {
        if (t->iflag & PIMIX_IGNCR)
            goto out;
        if (t->iflag & PIMIX_ICRNL)
            c = '\n';
    } else if (c == '\n' && (t->iflag & PIMIX_INLCR)) {
        c = '\r';
    }

    if (t->lflag & PIMIX_ISIG) {
        int sig = is_cc(tty, c, PIMIX_VINTR)   ? PIMIX_SIGINT
                  : is_cc(tty, c, PIMIX_VQUIT) ? PIMIX_SIGQUIT
                  : is_cc(tty, c, PIMIX_VSUSP) ? PIMIX_SIGTSTP
                                               : 0;

        if (sig) {
            // what was typed for, or written by, the program being interrupted is of no use
            if (!(t->lflag & PIMIX_NOFLSH)) {
                tty->head = tty->count = tty->finished = 0;
                tty->driver->discard(tty);
            }
            if (t->lflag & PIMIX_ECHO)
                echo(tty, c);
            tty_job_signal(tty, sig);
            goto out;
        }
    }

    if (!(t->lflag & PIMIX_ICANON)) {
        if (tty->count < TTY_INPUT_SIZE) {
            *slot(tty, tty->count++) = c;
            if (t->lflag & PIMIX_ECHO)
                echo(tty, c);
        }
        waitq_wake_all(&tty->read_wait);
        poll_notify();
        goto out;
    }

    // terminal programs differ in which of these the backspace key sends
    if (is_cc(tty, c, PIMIX_VERASE) || (c == '\b' && t->cc[PIMIX_VERASE] == DEL)) {
        erase(tty);
    } else if (is_cc(tty, c, PIMIX_VKILL)) {
        while (erase(tty))
            ;
    } else if (is_cc(tty, c, PIMIX_VEOF) || c == '\n' || is_cc(tty, c, PIMIX_VEOL)) {
        // the character that ends a line is kept with it, so that the reader knows where the
        // line stops; ordinary characters always leave one place free for it
        if (tty->count < TTY_INPUT_SIZE) {
            *slot(tty, tty->count++) = c;
            tty->finished = tty->count;
        }
        if (c == '\n' && (t->lflag & (PIMIX_ECHO | PIMIX_ECHONL)))
            echo(tty, c);
        waitq_wake_all(&tty->read_wait);
        poll_notify();
    } else if (tty->count < TTY_INPUT_SIZE - 1) {
        *slot(tty, tty->count++) = c;
        if (t->lflag & PIMIX_ECHO)
            echo(tty, c);
    } else if (t->lflag & PIMIX_ECHO) {
        emit(tty, "\a", 1);
    }
out:
    irq_restore(state);
}

void tty_output_ready(struct tty *tty)
{
    waitq_wake_all(&tty->write_wait);
    poll_notify();
}

// How many bytes a read could take now, or 0 if it has to wait; interrupts must be disabled.
static size_t readable(const struct tty *tty, size_t n)
{
    if (tty->termios.lflag & PIMIX_ICANON)
        return tty->finished;

    size_t least = tty->termios.cc[PIMIX_VMIN];
    if (least > n)
        least = n;
    return tty->count >= least ? tty->count : 0;
}

long tty_read(struct tty *tty, void *buf, size_t n, int nonblock)
{
    uint8_t *out = buf;
    size_t got = 0;
    int refused = tty_job_check(tty, PIMIX_SIGTTIN);

    if (refused)
        return refused;

    uint32_t state = irq_save();
    int canonical = (tty->termios.lflag & PIMIX_ICANON) != 0;
    // in tenths of a second: how long to wait for input that is read as it comes
    uint32_t wait = canonical ? 0 : tty->termios.cc[PIMIX_VTIME];
    int timed_out = 0;

    if (!n) {
        irq_restore(state);
        return 0;
    }
    while (!readable(tty, n) && !timed_out && !tty->hung_up) {
        // with a time and no least number of bytes, the wait is for the first byte only
        if (!canonical && !tty->termios.cc[PIMIX_VMIN] && (!wait || tty->count))
            break;
        if (nonblock) {
            irq_restore(state);
            return -EAGAIN;
        }
        // with both, the time is how long to wait for the next byte once one has come
        uint32_t ticks = wait && (tty->count || !tty->termios.cc[PIMIX_VMIN]) ? wait * HZ / 10 : 0;
        int woken = waitq_sleep_signal(&tty->read_wait, ticks);

        if (woken == -EINTR) {
            irq_restore(state);
            return -EINTR;
        }
        timed_out = woken == -ETIMEDOUT;
        canonical = (tty->termios.lflag & PIMIX_ICANON) != 0;
    }

    while (got < n && tty->count && (!canonical || tty->finished)) {
        uint8_t c = tty->input[tty->head];

        tty->head = (uint16_t)((tty->head + 1) % TTY_INPUT_SIZE);
        tty->count--;
        if (!canonical) {
            // what was typed as lines before the mode changed is read as plain bytes
            if (tty->finished)
                tty->finished--;
            out[got++] = c;
            continue;
        }
        tty->finished--;
        // the end-of-file character ends the line without being part of it
        if (is_cc(tty, c, PIMIX_VEOF))
            break;
        out[got++] = c;
        if (c == '\n' || is_cc(tty, c, PIMIX_VEOL))
            break;
    }
    // whatever feeds a pseudo terminal may have been waiting for room
    if (got)
        poll_notify();
    irq_restore(state);
    return (long)got;
}

long tty_write(struct tty *tty, const void *buf, size_t n, int nonblock)
{
    const uint8_t *in = buf;
    size_t done = 0;
    int err = (tty->termios.lflag & PIMIX_TOSTOP) ? tty_job_check(tty, PIMIX_SIGTTOU) : 0;

    if (err)
        return err;

    uint32_t state = irq_save();
    while (done < n) {
        if (tty->hung_up) {
            err = -EIO;
            break;
        }

        int newline = in[done] == '\n' && (tty->termios.oflag & PIMIX_OPOST) && (tty->termios.oflag & PIMIX_ONLCR);

        if (tty->driver->room(tty) < (newline ? 2u : 1u)) {
            tty->driver->start(tty);
            // a driver that took some at once has already said so, to nobody
            if (tty->driver->room(tty) >= (newline ? 2u : 1u))
                continue;
            if (nonblock) {
                err = -EAGAIN;
                break;
            }
            if (waitq_sleep_signal(&tty->write_wait, 0) == -EINTR) {
                err = -EINTR;
                break;
            }
            continue;
        }
        if (newline)
            tty->driver->put(tty, '\r');
        tty->driver->put(tty, in[done++]);
    }
    tty->driver->start(tty);
    irq_restore(state);
    // what was written before the wait is reported, and the caller writes the rest again
    return done || !n ? (long)done : err;
}

static void drain(struct tty *tty)
{
    uint32_t state = irq_save();

    while (tty->driver->busy(tty)) {
        irq_restore(state);
        ksleep_ticks(1);
        state = irq_save();
    }
    irq_restore(state);
}

static void discard_input(struct tty *tty)
{
    uint32_t state = irq_save();

    tty->head = tty->count = tty->finished = 0;
    irq_restore(state);
}

int tty_ioctl(struct tty *tty, unsigned long request, void *arg)
{
    uint32_t state, old_in, old_out, old_lflag;

    switch (request) {
    case PIMIX_TCGETS:
        if (!user_writable(arg, sizeof tty->termios))
            return -EFAULT;
        memcpy(arg, &tty->termios, sizeof tty->termios);
        return 0;
    case PIMIX_TCSETS:
    case PIMIX_TCSETSW:
    case PIMIX_TCSETSF:
        if (!user_readable(arg, sizeof tty->termios))
            return -EFAULT;
        if (request != PIMIX_TCSETS)
            drain(tty);
        state = irq_save();
        if (request == PIMIX_TCSETSF)
            tty->head = tty->count = tty->finished = 0;
        old_in = tty->termios.ispeed;
        old_out = tty->termios.ospeed;
        old_lflag = tty->termios.lflag;
        memcpy(&tty->termios, arg, sizeof tty->termios);
        // What was typed while lines were not waited for can be read as it stands once they are,
        // as on Linux: a line editor leaves what was typed after its line for the program it starts.
        if (!(old_lflag & PIMIX_ICANON) && (tty->termios.lflag & PIMIX_ICANON))
            tty->finished = tty->count;
        // output held by a stop character would otherwise wait for a start that is now
        // an ordinary character
        if (tty->stopped && !(tty->termios.iflag & PIMIX_IXON)) {
            tty->stopped = 0;
            tty->driver->start(tty);
        }
        // a line that was being typed can be read at once if lines are no longer waited for
        waitq_wake_all(&tty->read_wait);
        poll_notify();
        irq_restore(state);
        if (tty->driver->configure && (tty->termios.ispeed != old_in || tty->termios.ospeed != old_out)) {
            int err = tty->driver->configure(tty);

            if (err) {
                tty->termios.ispeed = old_in;
                tty->termios.ospeed = old_out;
                return err;
            }
        }
        return 0;
    case PIMIX_TIOCGWINSZ:
        if (!user_writable(arg, sizeof tty->winsize))
            return -EFAULT;
        memcpy(arg, &tty->winsize, sizeof tty->winsize);
        return 0;
    case PIMIX_TIOCSWINSZ: {
        struct pimix_winsize size;

        if (!user_readable(arg, sizeof size))
            return -EFAULT;
        memcpy(&size, arg, sizeof size);
        tty_resize(tty, size.row, size.col);
        return 0;
    }
    case PIMIX_TCFLSH:
        if ((uintptr_t)arg < 1 || (uintptr_t)arg > 3)
            return -EINVAL;
        if ((uintptr_t)arg & 1)
            discard_input(tty);
        if ((uintptr_t)arg & 2) {
            state = irq_save();
            tty->driver->discard(tty);
            irq_restore(state);
        }
        return 0;
    case PIMIX_TCDRAIN:
        drain(tty);
        return 0;
    case PIMIX_FIONREAD: {
        if (!user_writable(arg, sizeof(int)))
            return -EFAULT;
        state = irq_save();
        int available = (tty->termios.lflag & PIMIX_ICANON) ? tty->finished : tty->count;
        irq_restore(state);
        memcpy(arg, &available, sizeof available);
        return 0;
    }
    default: {
        int err = tty_job_ioctl(tty, request, arg);

        if (err == -ENOTTY && tty->driver->ioctl)
            err = tty->driver->ioctl(tty, request, arg);
        return err;
    }
    }
}

void tty_resize(struct tty *tty, unsigned rows, unsigned cols)
{
    uint32_t state = irq_save();
    int changed = tty->winsize.row != rows || tty->winsize.col != cols;

    tty->winsize.row = (uint16_t)rows;
    tty->winsize.col = (uint16_t)cols;
    irq_restore(state);
    if (changed)
        tty_job_signal(tty, PIMIX_SIGWINCH);
}

static int file_open(struct file *f)
{
    struct tty *tty = f->data;

    if (!tty->opens && tty->driver->open) {
        int err = tty->driver->open(tty);

        if (err)
            return err;
    }
    tty->opens++;
    tty_job_open(tty, f->flags);
    return 0;
}

static void file_close(struct file *f)
{
    struct tty *tty = f->data;

    if (!--tty->opens && tty->driver->close)
        tty->driver->close(tty);
}

static long file_read(struct file *f, void *buf, size_t n)
{
    return tty_read(f->data, buf, n, (f->flags & PIMIX_O_NONBLOCK) != 0);
}

static long file_write(struct file *f, const void *buf, size_t n)
{
    return tty_write(f->data, buf, n, (f->flags & PIMIX_O_NONBLOCK) != 0);
}

static int file_ioctl(struct file *f, unsigned long request, void *arg)
{
    return tty_ioctl(f->data, request, arg);
}

unsigned tty_poll(struct tty *tty)
{
    return (readable(tty, 1) ? PIMIX_POLLIN : 0) |
           (!tty->stopped && tty->driver->room(tty) ? PIMIX_POLLOUT : 0) | (tty->hung_up ? PIMIX_POLLHUP : 0) |
           (tty->driver->shown && tty->driver->shown(tty) ? PIMIX_POLLPRI : 0);
}

void tty_hangup(struct tty *tty)
{
    uint32_t state = irq_save();
    int leader = tty->session, foreground = tty->pgrp;

    tty->hung_up = 1;
    waitq_wake_all(&tty->read_wait);
    waitq_wake_all(&tty->write_wait);
    poll_notify();
    irq_restore(state);
    if (foreground) {
        signal_send_group(foreground, PIMIX_SIGHUP);
        // a stopped program has to run to take the signal
        signal_send_group(foreground, PIMIX_SIGCONT);
    }
    if (leader && leader != foreground)
        signal_send_group(leader, PIMIX_SIGHUP);
}

static unsigned file_poll(struct file *f)
{
    return tty_poll(f->data);
}

static const struct file_ops tty_file_ops = {
    .open = file_open,
    .close = file_close,
    .read = file_read,
    .write = file_write,
    .ioctl = file_ioctl,
    .poll = file_poll,
};

int tty_register(struct tty *tty, const char *name)
{
    strncpy(tty->name, name, sizeof tty->name - 1);
    return dev_register(name, &tty_file_ops, 0620, tty);
}

struct tty *tty_of_file(const struct file *f)
{
    return f && f->ops == &tty_file_ops ? f->data : NULL;
}

// /dev/tty becomes, in the file that opened it, the terminal it stands for.
static int controlling_open(struct file *f)
{
    struct tty *tty = tty_job_controlling();

    if (!tty)
        return -ENXIO;
    f->ops = &tty_file_ops;
    f->data = tty;
    // counted as any other way of opening the terminal is, since closing it is
    return file_open(f);
}

static const struct file_ops controlling_ops = {
    .open = controlling_open,
};

int tty_register_controlling(void)
{
    return dev_register("tty", &controlling_ops, 0666, NULL);
}

static struct tty *console[2];

static long console_read(struct file *f, void *buf, size_t n)
{
    return tty_read(console[0], buf, n, (f->flags & PIMIX_O_NONBLOCK) != 0);
}

static long console_write(struct file *f, const void *buf, size_t n)
{
    // the second terminal gets what it has room for at once, so that a screen nobody is
    // looking at cannot hold up what is written to the first
    if (console[1])
        tty_write(console[1], buf, n, 1);
    return tty_write(console[0], buf, n, (f->flags & PIMIX_O_NONBLOCK) != 0);
}

static int console_ioctl(struct file *f, unsigned long request, void *arg)
{
    (void)f;
    return tty_ioctl(console[0], request, arg);
}

static unsigned console_poll(struct file *f)
{
    (void)f;
    return tty_poll(console[0]);
}

static const struct file_ops console_ops = {
    .read = console_read,
    .write = console_write,
    .ioctl = console_ioctl,
    .poll = console_poll,
};

int tty_register_console(struct tty *first, struct tty *second)
{
    console[0] = first;
    console[1] = second;
    return dev_register("console", &console_ops, 0600, NULL);
}
