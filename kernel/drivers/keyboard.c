// The PicoCalc's keyboard: a task asks the controller for what the keys have done, several
// times a second because the controller has no way to say that something happened, and turns
// each key into the bytes a terminal sends for it.

#include <errno.h>
#include <string.h>

#include "core/arch.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/signal.h"
#include "drivers/kbc.h"
#include "fs/dev.h"
#include "fs/poll.h"
#include "pimix/abi.h"
#include "tty/vt.h"

#define KEY_ALT       0xa1
#define KEY_SHIFT_L   0xa2
#define KEY_SHIFT_R   0xa3
#define KEY_SYM       0xa4
#define KEY_CTRL      0xa5
#define KEY_ENTER     0x0a
#define KEY_BACKSPACE 0x08
#define KEY_ESC       0xb1
#define KEY_LEFT      0xb4
#define KEY_UP        0xb5
#define KEY_DOWN      0xb6
#define KEY_RIGHT     0xb7
#define KEY_CAPS      0xc1
#define KEY_BREAK     0xd0
#define KEY_INSERT    0xd1
#define KEY_HOME      0xd2
#define KEY_DEL       0xd4
#define KEY_END       0xd5
#define KEY_PAGE_UP   0xd6
#define KEY_PAGE_DOWN 0xd7
#define KEY_F1        0x81
#define KEY_F9        0x89
#define KEY_F10       0x90
#define KEY_POWER     0x91

#define POLL_MS        20
#define BATTERY_POLLS  (30000 / POLL_MS)
// the charge, in percent, at which a warning is given and at which the system shuts down
#define BATTERY_LOW    10
#define BATTERY_EMPTY  3

// shift has a bit for each of the two Shift keys
static uint8_t ctrl, alt, shift;
// the key last pressed and not yet let go, so that the controller's repeats of it are known
static uint8_t down_key;

// What the keys have done, for programs that have /dev/kbd open: while any has, the keys go
// to them and type nothing at a terminal. When the queue is full the oldest is dropped.
#define RAW_EVENTS 64
static struct pimix_key_event raw[RAW_EVENTS];
static unsigned raw_head, raw_count, raw_opens;
static struct waitq raw_wait = WAITQ_INIT(raw_wait);

static void raw_put(uint8_t what, uint8_t key)
{
    if (raw_count == RAW_EVENTS) {
        raw_head = (raw_head + 1) % RAW_EVENTS;
        raw_count--;
    }
    raw[(raw_head + raw_count++) % RAW_EVENTS] = (struct pimix_key_event){ what, key };
    waitq_wake_all(&raw_wait);
    poll_notify();
}

static int raw_open(struct file *f)
{
    (void)f;
    if (!raw_opens++)
        raw_head = raw_count = 0;
    return 0;
}

static void raw_close(struct file *f)
{
    (void)f;
    raw_opens--;
}

static long raw_read(struct file *f, void *buf, size_t n)
{
    struct pimix_key_event *out = buf;
    size_t events = n / sizeof *out, done = 0;

    if (!events)
        return n ? -EINVAL : 0;
    while (!raw_count) {
        if (f->flags & PIMIX_O_NONBLOCK)
            return -EAGAIN;

        uint32_t state = irq_save();
        int err = raw_count ? 0 : waitq_sleep_signal(&raw_wait, 0);

        irq_restore(state);
        if (err == -EINTR)
            return -EINTR;
    }
    while (done < events && raw_count) {
        out[done++] = raw[raw_head];
        raw_head = (raw_head + 1) % RAW_EVENTS;
        raw_count--;
    }
    return (long)(done * sizeof *out);
}

static unsigned raw_poll(struct file *f)
{
    (void)f;
    return raw_count ? PIMIX_POLLIN : 0;
}

static const struct file_ops raw_ops = { .open = raw_open, .close = raw_close, .read = raw_read, .poll = raw_poll };

// The bytes for a key, as the Linux console sends them, which is what TERM=linux promises;
// returns how many, which is 0 for a key that types nothing.
static size_t key_bytes(uint8_t key, char out[8])
{
    const char *seq = NULL;
    size_t n = 0;

    if (alt && key != KEY_ALT)
        out[n++] = 0x1b;
    switch (key) {
    case KEY_ENTER: out[n++] = '\r'; return n;
    case KEY_BACKSPACE: out[n++] = 0x7f; return n;
    case KEY_ESC: out[n++] = 0x1b; return n;
    // Shift and Esc together, which the keyboard marks Brk, is the interrupt key
    case KEY_BREAK: out[n++] = 0x03; return n;
    case KEY_UP: seq = vt_application_keys() ? "\033OA" : "\033[A"; break;
    case KEY_DOWN: seq = vt_application_keys() ? "\033OB" : "\033[B"; break;
    // Shift with these two is sent as xterm sends it, since the Linux console has nothing for
    // it; editors take it to move by a word. With the other two arrows the controller reports
    // the keys for paging instead.
    case KEY_RIGHT: seq = shift ? "\033[1;2C" : vt_application_keys() ? "\033OC" : "\033[C"; break;
    case KEY_LEFT: seq = shift ? "\033[1;2D" : vt_application_keys() ? "\033OD" : "\033[D"; break;
    case KEY_HOME: seq = "\033[1~"; break;
    case KEY_INSERT: seq = "\033[2~"; break;
    case KEY_DEL: seq = "\033[3~"; break;
    case KEY_END: seq = "\033[4~"; break;
    case KEY_PAGE_UP: seq = "\033[5~"; break;
    case KEY_PAGE_DOWN: seq = "\033[6~"; break;
    case KEY_F1: seq = "\033[[A"; break;
    case KEY_F1 + 1: seq = "\033[[B"; break;
    case KEY_F1 + 2: seq = "\033[[C"; break;
    case KEY_F1 + 3: seq = "\033[[D"; break;
    case KEY_F1 + 4: seq = "\033[[E"; break;
    case KEY_F1 + 5: seq = "\033[17~"; break;
    case KEY_F1 + 6: seq = "\033[18~"; break;
    case KEY_F1 + 7: seq = "\033[19~"; break;
    case KEY_F9: seq = "\033[20~"; break;
    case KEY_F10: seq = "\033[21~"; break;
    default: break;
    }
    if (seq) {
        // the escape that Alt adds would make a different sequence of these
        n = strlen(seq);
        memcpy(out, seq, n);
        return n;
    }
    if (key >= 0x80)
        return 0;
    if (ctrl) {
        // the sequence terminals send for a tab backwards, which Shift cannot make here
        // because the controller reports Shift and Tab as the Home key
        if (key == '\t') {
            memcpy(out, "\033[Z", 3);
            return 3;
        }
        if (key >= '@' && key <= '_')
            key &= 0x1f;
        else if (key >= 'a' && key <= 'z')
            key &= 0x1f;
        else if (key == ' ' || key == '2')
            key = 0;
        else if (key >= '3' && key <= '7')
            key = (uint8_t)(0x1b + key - '3');
        else if (key == '8' || key == '?')
            key = 0x7f;
    }
    out[n++] = (char)key;
    return n;
}

// Scrolls the screen, if the key is one that does. Ctrl with Up and Down is what starts it, as
// no program is sent those; Alt would not do, because with Shift, which paging needs, it sets
// the controller's Caps Lock or Num Lock. Once scrolled back the keys that move through a file
// in more(1) need no Ctrl.
static int scroll(uint8_t key)
{
    int back = vt_scrolled_back();

    if (!ctrl && !back)
        return 0;
    switch (key) {
    case KEY_UP: vt_scroll(VT_LINE_UP); return 1;
    case KEY_DOWN: vt_scroll(VT_LINE_DOWN); return 1;
    case KEY_PAGE_UP: vt_scroll(VT_PAGE_UP); return 1;
    case KEY_PAGE_DOWN: vt_scroll(VT_PAGE_DOWN); return 1;
    default: break;
    }
    if (!back)
        return 0;
    switch (key) {
    case KEY_HOME: vt_scroll(VT_OLDEST); return 1;
    case KEY_END:
    case KEY_ESC: vt_scroll(VT_BOTTOM); return 1;
    default: return 0;
    }
}

static void type(uint8_t key)
{
    char bytes[8];
    size_t n = key_bytes(key, bytes);

    if (n)
        vt_key(bytes, n);
}

static void key_event(uint8_t what, uint8_t key)
{
    int down = what == KBC_KEY_PRESSED;

    if (raw_opens)
        raw_put(what, key);
    switch (key) {
    case KEY_CTRL:
        if (what != KBC_KEY_HELD)
            ctrl = (uint8_t)down;
        return;
    case KEY_ALT:
        if (what != KBC_KEY_HELD)
            alt = (uint8_t)down;
        return;
    case KEY_SHIFT_L:
    case KEY_SHIFT_R:
        // the controller has already applied these to the keys it reports, all but the arrows
        if (what != KBC_KEY_HELD)
            shift = (uint8_t)(down ? shift | (key == KEY_SHIFT_L ? 1 : 2) : shift & (key == KEY_SHIFT_L ? ~1 : ~2));
        return;
    case KEY_SYM:
    case KEY_CAPS:
        return;
    default:
        break;
    }

    if (what == KBC_KEY_RELEASED) {
        if (key == down_key)
            down_key = 0;
        return;
    }

    // From 300 ms after a key goes down the controller sends it again every 100 ms, as pressed
    // for keys that type and as held for the others; that is the only repeat, and what a key
    // does other than type is done only once.
    int again = what == KBC_KEY_HELD || key == down_key;

    down_key = key;
    if (key == KEY_POWER) {
        if (!again) {
            kprintf("power key pressed\n");
            signal_post(1, PIMIX_SIGPWR);
        }
    } else if (ctrl && alt && key == KEY_DEL) {
        if (!again)
            signal_post(1, PIMIX_SIGINT);
    } else if (alt && key >= KEY_F1 && key < KEY_F1 + VT_COUNT) {
        if (!again)
            vt_switch(key - KEY_F1);
    } else if (!raw_opens && !scroll(key)) {
        type(key);
    }
}

static void check_battery(void)
{
    static uint8_t seen_charged, warned;
    uint8_t reply[2];

    if (kbc_read(KBC_REG_BATTERY, reply))
        return;

    unsigned level = reply[1] & 0x7f;

    // A PicoCalc run from its USB port with no cells in it may well report no charge at all,
    // so only a battery that has been seen with charge in it is taken to have run down.
    if ((reply[1] & 0x80) || level > BATTERY_LOW) {
        seen_charged = 1;
        warned = 0;
        return;
    }
    if (!seen_charged)
        return;
    if (level <= BATTERY_EMPTY) {
        kprintf_alert("battery at %u%%: shutting down\n", level);
        signal_post(1, PIMIX_SIGPWR);
        seen_charged = 0;
    } else if (!warned) {
        kprintf_alert("battery at %u%%\n", level);
        warned = 1;
    }
}

static void keyboard_task(void *arg)
{
    unsigned polls = 0;

    (void)arg;
    for (;;) {
        uint8_t event[2];
        int err = 0;

        // the controller's queue holds 31; taking no more than that at once keeps a stuck
        // controller from holding this task for ever
        for (int i = 0; i < 32; i++) {
            err = kbc_read(KBC_REG_KEY, event);
            if (err || !event[0])
                break;
            key_event(event[0], event[1]);
        }
        if (err) {
            ksleep_ms(500);
            continue;
        }
        if (polls++ % BATTERY_POLLS == 0)
            check_battery();
        ksleep_ms(POLL_MS);
    }
}

void keyboard_init(void)
{
    if (dev_register("kbd", &raw_ops, 0440, NULL) < 0)
        kprintf("keyboard: no room for /dev/kbd\n");
    kthread_create("keyboard", keyboard_task, NULL, PRIO_KERNEL, KSTACK_SIZE);
}
