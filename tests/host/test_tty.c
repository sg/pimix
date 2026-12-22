// The terminal layer, with a device that records what is sent to it.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "fs/dev.h"
#include "tty/tty.h"

// What the terminal layer needs from the rest of the kernel.

static char sent[4096];
static size_t sent_len, space = sizeof sent;
static int sleeps, wakes, timeouts_asked, starts;
static struct tty tty;
extern int tty_job_signals;
// what to type when a reader goes to sleep, as an interrupt would while it waited
static const char *typed_while_asleep;

int waitq_sleep(struct waitq *q, uint32_t ticks)
{
    (void)q;
    sleeps++;
    if (typed_while_asleep) {
        const char *text = typed_while_asleep;

        typed_while_asleep = NULL;
        for (; *text; text++)
            tty_input(&tty, (uint8_t)*text);
        return 0;
    }
    if (ticks) {
        timeouts_asked++;
        return -ETIMEDOUT;
    }
    printf("FAIL the code under test went to sleep, which nothing here would end\n");
    exit(1);
}

int waitq_sleep_signal(struct waitq *q, uint32_t ticks)
{
    return waitq_sleep(q, ticks);
}

void waitq_wake_all(struct waitq *q)
{
    (void)q;
    wakes++;
}

void ksleep_ticks(uint32_t ticks)
{
    (void)ticks;
}

int user_readable(const void *p, size_t n)
{
    (void)n;
    return p != NULL;
}

int user_writable(const void *p, size_t n)
{
    (void)n;
    return p != NULL;
}

int dev_register(const char *name, const struct file_ops *ops, uint32_t mode, void *data)
{
    (void)name;
    (void)ops;
    (void)mode;
    (void)data;
    return 0;
}

static int polls_told;

void poll_notify(void)
{
    polls_told++;
}

// The groups that tty_hangup() sent a signal, as bits, and the signals.
static int groups_signalled;
static int signals_sent;

int signal_send_group(int pgid, int sig)
{
    groups_signalled |= 1 << pgid;
    signals_sent |= 1 << sig;
    return 0;
}

static size_t room(struct tty *t)
{
    (void)t;
    return space;
}

static void put(struct tty *t, uint8_t c)
{
    (void)t;
    sent[sent_len++] = (char)c;
    space--;
}

static void start(struct tty *t)
{
    (void)t;
    starts++;
}

static int busy(struct tty *t)
{
    (void)t;
    return 0;
}

static void discard(struct tty *t)
{
    (void)t;
    sent_len = 0;
}

static const struct tty_driver driver = { .room = room, .put = put, .start = start, .busy = busy, .discard = discard };

// Helpers.

static void type(const char *text)
{
    for (; *text; text++)
        tty_input(&tty, (uint8_t)*text);
}

// What has been sent since the last call, as a string with control characters made visible.
static const char *output(void)
{
    static char shown[8192];
    size_t at = 0;

    for (size_t i = 0; i < sent_len; i++) {
        unsigned char c = (unsigned char)sent[i];

        if (c == '\r')
            at += (size_t)sprintf(shown + at, "\\r");
        else if (c == '\n')
            at += (size_t)sprintf(shown + at, "\\n");
        else if (c == '\b')
            at += (size_t)sprintf(shown + at, "\\b");
        else if (c == '\a')
            at += (size_t)sprintf(shown + at, "\\a");
        else if (c < 0x20 || c == 0x7f)
            at += (size_t)sprintf(shown + at, "<%02x>", c);
        else
            shown[at++] = (char)c;
    }
    shown[at] = 0;
    sent_len = 0;
    space = sizeof sent;
    return shown;
}

static int same(const char *a, const char *b)
{
    if (strcmp(a, b) != 0)
        printf("     got \"%s\", expected \"%s\"\n", a, b);
    return strcmp(a, b) == 0;
}

// Reads once and returns what came as a string, or "<error N>".
static const char *get(size_t n, int nonblock)
{
    static char buf[2048];
    long got = tty_read(&tty, buf, n < sizeof buf ? n : sizeof buf - 1, nonblock);

    if (got < 0)
        snprintf(buf, sizeof buf, "<error %ld>", got);
    else
        buf[got] = 0;
    return buf;
}

static void set(uint32_t lflag, int min, int time)
{
    struct pimix_termios t;

    CHECK(tty_ioctl(&tty, PIMIX_TCGETS, &t) == 0);
    t.lflag = lflag;
    t.cc[PIMIX_VMIN] = (uint8_t)min;
    t.cc[PIMIX_VTIME] = (uint8_t)time;
    CHECK(tty_ioctl(&tty, PIMIX_TCSETS, &t) == 0);
}

#define COOKED (PIMIX_ECHO | PIMIX_ECHOE | PIMIX_ECHOK | PIMIX_ICANON | PIMIX_IEXTEN | PIMIX_ISIG)

static void test_lines(void)
{
    int available = -1;

    // nothing can be read until the line is finished, and then it comes with its newline
    type("ls -l");
    CHECK(same(output(), "ls -l"));
    CHECK(same(get(100, 1), "<error -11>"));
    CHECK(tty_ioctl(&tty, PIMIX_FIONREAD, &available) == 0 && available == 0);
    wakes = 0;
    type("\r");
    CHECK(wakes == 1 && same(output(), "\\r\\n"));
    CHECK(tty_ioctl(&tty, PIMIX_FIONREAD, &available) == 0 && available == 6);
    CHECK(same(get(100, 1), "ls -l\n"));
    CHECK(same(get(100, 1), "<error -11>"));

    // a reader that asks for less gets the line in pieces, and never more than one line
    type("first\nsecond\n");
    output();
    CHECK(same(get(3, 1), "fir") && same(get(100, 1), "st\n") && same(get(100, 1), "second\n"));

    // the erase key takes back one character and what the terminal shows of it, either of
    // the codes a backspace key may send
    type("cax\x7ft\n");
    CHECK(same(output(), "cax\\b \\bt\\r\\n") && same(get(100, 1), "cat\n"));
    type("x\b\x7f\x7f\by\n");
    CHECK(same(output(), "x\\b \\by\\r\\n") && same(get(100, 1), "y\n"));
    // a control character is shown as two, and both go when it is erased
    type("a\x01\x7f\n");
    CHECK(same(output(), "a^A\\b\\b  \\b\\b\\r\\n") && same(get(100, 1), "a\n"));
    // the kill key takes back the whole line, but nothing of the lines before it
    type("kept\nall of this\x15new\n");
    CHECK(same(get(100, 1), "kept\n") && same(get(100, 1), "new\n"));
    output();
    // the interrupt key takes back all that was typed and not read, and asks for the signal
    tty_job_signals = 0;
    type("left over\nrm -rf\x03");
    CHECK(tty_job_signals == 1 << PIMIX_SIGINT && same(output(), "^C"));
    type("ok\n\x1c\x1a");
    CHECK(tty_job_signals == (1 << PIMIX_SIGINT | 1 << PIMIX_SIGQUIT | 1 << PIMIX_SIGTSTP));
    CHECK(same(output(), "^Z") && same(get(100, 1), "<error -11>"));
    type("ok\n");
    CHECK(same(output(), "ok\\r\\n") && same(get(100, 1), "ok\n"));

    // the end-of-file key ends a line without a newline, and on an empty line the file
    type("partial\x04");
    CHECK(same(output(), "partial") && same(get(100, 1), "partial"));
    type("\x04");
    CHECK(tty_ioctl(&tty, PIMIX_FIONREAD, &available) == 0 && available == 1);
    CHECK(same(get(100, 1), "") && same(get(100, 1), "<error -11>"));
    type("\x04more\n");
    CHECK(same(get(100, 1), "") && same(get(100, 1), "more\n"));
    output();

    // a reader that waits is woken by the line that is typed while it sleeps
    typed_while_asleep = "typed later\n";
    sleeps = 0;
    CHECK(same(get(100, 0), "typed later\n") && sleeps == 1);
    CHECK(tty_read(&tty, NULL, 0, 0) == 0);
    output();

    // a line longer than the terminal keeps is cut, with a bell for each character dropped,
    // and the newline still ends it
    for (int i = 0; i < TTY_INPUT_SIZE + 10; i++)
        type("z");
    CHECK(strstr(output(), "z\\a\\a") != NULL);
    type("\n\n\n");
    const char *line = get(2000, 1);
    CHECK(strlen(line) == TTY_INPUT_SIZE && line[TTY_INPUT_SIZE - 1] == '\n' && line[0] == 'z');
    CHECK(same(get(100, 1), "<error -11>"));
    output();
}

static void test_settings(void)
{
    struct pimix_termios t, saved;
    struct pimix_winsize size;

    CHECK(tty_ioctl(&tty, PIMIX_TCGETS, &saved) == 0);
    CHECK((saved.lflag & PIMIX_ICANON) && (saved.lflag & PIMIX_ECHO) && saved.cc[PIMIX_VERASE] == 0x7f);
    CHECK(tty_ioctl(&tty, PIMIX_TCGETS, NULL) == -EFAULT && tty_ioctl(&tty, PIMIX_TCSETS, NULL) == -EFAULT);
    CHECK(tty_ioctl(&tty, 0x1234, &t) == -ENOTTY);
    CHECK(tty_ioctl(&tty, PIMIX_TIOCGWINSZ, &size) == 0 && size.row == 24 && size.col == 80);
    size.row = 40;
    size.col = 53;
    CHECK(tty_ioctl(&tty, PIMIX_TIOCSWINSZ, &size) == 0);
    CHECK(tty_ioctl(&tty, PIMIX_TIOCGWINSZ, &size) == 0 && size.row == 40 && size.col == 53);

    // without echo nothing is sent back, except the newline if that alone is asked for
    set(COOKED & ~PIMIX_ECHO, 1, 0);
    type("secret\x7f\n");
    CHECK(same(output(), "") && same(get(100, 1), "secre\n"));
    set((COOKED & ~PIMIX_ECHO) | PIMIX_ECHONL, 1, 0);
    type("secret\n");
    CHECK(same(output(), "\\r\\n") && same(get(100, 1), "secret\n"));

    // a different erase character, and carriage returns left as they are
    t = saved;
    t.cc[PIMIX_VERASE] = '#';
    t.iflag &= ~PIMIX_ICRNL;
    CHECK(tty_ioctl(&tty, PIMIX_TCSETS, &t) == 0);
    type("ab#c\r\x7f\n");
    CHECK(same(get(100, 1), "ac\r\x7f\n"));
    output();
    t.iflag |= PIMIX_IGNCR;
    CHECK(tty_ioctl(&tty, PIMIX_TCSETS, &t) == 0);
    type("a\rb\n");
    CHECK(same(get(100, 1), "ab\n"));
    output();

    // setting with a flush throws away what was typed and not read
    type("typed ahead\n");
    CHECK(tty_ioctl(&tty, PIMIX_TCSETSF, &saved) == 0);
    CHECK(same(get(100, 1), "<error -11>"));
    type("again\n");
    CHECK(tty_ioctl(&tty, PIMIX_TCFLSH, (void *)1) == 0 && same(get(100, 1), "<error -11>"));
    CHECK(tty_ioctl(&tty, PIMIX_TCFLSH, (void *)0) == -EINVAL && tty_ioctl(&tty, PIMIX_TCDRAIN, NULL) == 0);
    output();
}

static void test_raw(void)
{
    int available = 0;

    // each byte as it comes, with no editing and no echo
    set(0, 1, 0);
    type("a\x7f\x03\x04\r");
    CHECK(same(output(), ""));
    CHECK(tty_ioctl(&tty, PIMIX_FIONREAD, &available) == 0 && available == 5);
    CHECK(same(get(2, 1), "a\x7f") && same(get(100, 1), "\x03\x04\n"));
    CHECK(same(get(100, 1), "<error -11>"));
    typed_while_asleep = "k";
    CHECK(same(get(100, 0), "k"));

    // at least so many bytes, or as many as were asked for if that is fewer
    set(0, 3, 0);
    type("ab");
    CHECK(same(get(100, 1), "<error -11>") && same(get(2, 1), "ab"));
    type("abc");
    CHECK(same(get(100, 1), "abc"));

    // with no least number, a read takes what there is and does not wait
    set(0, 0, 0);
    CHECK(same(get(100, 0), ""));
    type("xy");
    CHECK(same(get(100, 0), "xy"));

    // with a time and no least number, it waits that long for the first byte
    set(0, 0, 3);
    sleeps = timeouts_asked = 0;
    CHECK(same(get(100, 0), "") && sleeps == 1 && timeouts_asked == 1);
    typed_while_asleep = "\x1b";
    CHECK(same(get(100, 0), "\x1b"));
    type("q");
    sleeps = 0;
    CHECK(same(get(100, 0), "q") && sleeps == 0);

    // with both, the time runs between bytes, and not before the first
    set(0, 5, 2);
    type("ab");
    sleeps = timeouts_asked = 0;
    CHECK(same(get(100, 0), "ab") && sleeps == 1 && timeouts_asked == 1);
    typed_while_asleep = "c";
    sleeps = timeouts_asked = 0;
    CHECK(same(get(100, 0), "c") && sleeps == 2 && timeouts_asked == 1);

    // echo without editing sends each byte back as it is
    set(PIMIX_ECHO, 1, 0);
    type("a\x01\r");
    CHECK(same(output(), "a<01>\\r\\n") && same(get(100, 1), "a\x01\n"));

    // a line typed before the change to raw is still there to read, and what was typed in raw
    // mode can be read as it stands once lines are asked for again, as on Linux
    set(COOKED, 1, 0);
    type("whole\nhal");
    set(0, 1, 0);
    CHECK(same(get(100, 1), "whole\nhal"));
    type("raw");
    set(COOKED, 1, 0);
    CHECK(same(get(100, 1), "raw"));
    CHECK(same(get(100, 1), "<error -11>"));
    type("\n");
    CHECK(same(get(100, 1), "\n"));
    output();

    // more than the terminal keeps is dropped, not written over what is there
    set(0, 1, 0);
    for (int i = 0; i < TTY_INPUT_SIZE + 50; i++)
        tty_input(&tty, (uint8_t)('0' + i % 10));
    const char *all = get(2000, 1);
    CHECK(strlen(all) == TTY_INPUT_SIZE && all[0] == '0' && all[TTY_INPUT_SIZE - 1] == '0' + (TTY_INPUT_SIZE - 1) % 10);
    set(COOKED, 1, 0);
}

static void test_output(void)
{
    struct pimix_termios t;

    CHECK(tty_write(&tty, "one\ntwo\n", 8, 0) == 8 && same(output(), "one\\r\\ntwo\\r\\n"));
    CHECK(tty_write(&tty, "", 0, 0) == 0);

    // without waiting, a write takes what there is room for and never half a newline
    space = 4;
    CHECK(tty_write(&tty, "abc\ndef", 7, 1) == 3);
    CHECK(same(output(), "abc"));
    space = 5;
    CHECK(tty_write(&tty, "abc\ndef", 7, 1) == 4);
    CHECK(same(output(), "abc\\r\\n"));
    space = 0;
    CHECK(tty_write(&tty, "x", 1, 1) == -EAGAIN);
    space = sizeof sent;

    // an echo that does not fit is left out whole
    space = 1;
    type("\x01");
    CHECK(sent_len == 0);
    space = sizeof sent;
    type("\x7f");
    output();

    // the stop character holds output, which is the device's to obey, until the start
    // character; neither is passed on as input, and typing is still taken in between
    starts = 0;
    type("\x13");
    CHECK(tty.stopped && starts == 0);
    type("ls\n");
    CHECK(tty.stopped && same(get(100, 1), "ls\n"));
    type("\x11");
    CHECK(!tty.stopped && starts > 0 && same(get(100, 1), "<error -11>"));
    type("\x11");
    CHECK(!tty.stopped && same(get(100, 1), "<error -11>"));
    output();
    // a program that turns this off gets both characters as input, and held output is let go
    CHECK(tty_ioctl(&tty, PIMIX_TCGETS, &t) == 0);
    type("\x13");
    t.iflag &= ~PIMIX_IXON;
    t.lflag &= ~(PIMIX_ICANON | PIMIX_ECHO);
    starts = 0;
    CHECK(tty.stopped && tty_ioctl(&tty, PIMIX_TCSETS, &t) == 0 && !tty.stopped && starts == 1);
    type("\x13\x11");
    CHECK(!tty.stopped && same(get(100, 1), "\x13\x11"));
    t.iflag |= PIMIX_IXON;
    t.lflag |= PIMIX_ICANON | PIMIX_ECHO;
    CHECK(tty_ioctl(&tty, PIMIX_TCSETS, &t) == 0);

    // with output processing off, bytes go out as they are
    CHECK(tty_ioctl(&tty, PIMIX_TCGETS, &t) == 0);
    t.oflag &= ~PIMIX_OPOST;
    CHECK(tty_ioctl(&tty, PIMIX_TCSETSW, &t) == 0);
    CHECK(tty_write(&tty, "a\nb", 3, 0) == 3 && same(output(), "a\\nb"));
    t.oflag |= PIMIX_OPOST;
    CHECK(tty_ioctl(&tty, PIMIX_TCSETS, &t) == 0);
}

static void test_readiness_and_hanging_up(void)
{
    char c;

    space = 100;
    CHECK(tty_poll(&tty) == PIMIX_POLLOUT);
    polls_told = 0;
    // a line that is not finished is not yet something to read
    type("ab");
    CHECK(tty_poll(&tty) == PIMIX_POLLOUT);
    type("\r");
    CHECK(tty_poll(&tty) == (PIMIX_POLLIN | PIMIX_POLLOUT) && polls_told > 0);
    space = 0;
    CHECK(tty_poll(&tty) == PIMIX_POLLIN);
    space = 100;
    CHECK(same(get(100, 1), "ab\n") && tty_poll(&tty) == PIMIX_POLLOUT);
    output();

    tty.session = 3;
    tty.pgrp = 5;
    tty_hangup(&tty);
    CHECK(groups_signalled == (1 << 3 | 1 << 5) && signals_sent == (1 << PIMIX_SIGHUP | 1 << PIMIX_SIGCONT));
    CHECK(tty_poll(&tty) & PIMIX_POLLHUP);
    // nothing more will come, and nothing more can be sent
    CHECK(tty_read(&tty, &c, 1, 0) == 0);
    CHECK(tty_write(&tty, "x", 1, 0) == -EIO);
}

int main(void)
{
    tty_init(&tty, &driver, NULL);
    CHECK(tty_register(&tty, "console") == 0);
    test_lines();
    test_settings();
    test_raw();
    test_output();
    test_readiness_and_hanging_up();
    return check_result("tty");
}
