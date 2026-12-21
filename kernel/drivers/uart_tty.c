// The terminal on the console UART: the queue of what programs have written to it, which the
// UART driver sends when the kernel log has nothing, and the path from the UART's receiver to
// the terminal's input.

#include <errno.h>

#include "drivers/uart.h"
#include "tty/tty.h"

#define OUT_SIZE 1024

static struct tty console_tty;
// what has been written and not yet handed to the UART, oldest at head
static uint8_t out[OUT_SIZE];
static unsigned out_head, out_count;

static int next(void)
{
    if (!out_count || console_tty.stopped)
        return -1;

    int c = out[out_head];
    out_head = (out_head + 1) % OUT_SIZE;
    // writers that found the queue full are woken once there is room worth waking for
    if (--out_count == OUT_SIZE / 2)
        tty_output_ready(&console_tty);
    return c;
}

static void sent(void)
{
    tty_output_ready(&console_tty);
}

static void received(uint8_t c)
{
    tty_input(&console_tty, c);
}

static const struct uart_client uart_client = { .next = next, .sent = sent, .received = received };

static size_t room(struct tty *tty)
{
    (void)tty;
    return OUT_SIZE - out_count;
}

static void put(struct tty *tty, uint8_t c)
{
    (void)tty;
    out[(out_head + out_count++) % OUT_SIZE] = c;
}

static void start(struct tty *tty)
{
    (void)tty;
    uart_console_kick();
}

static int busy(struct tty *tty)
{
    (void)tty;
    return out_count || uart_console_sending();
}

static void discard(struct tty *tty)
{
    out_count = 0;
    tty_output_ready(tty);
}

static int configure(struct tty *tty)
{
    // the one line has one speed, so asking for two is asking for what cannot be
    if (tty->termios.ispeed != tty->termios.ospeed)
        return -EINVAL;
    return uart_console_set_speed(tty->termios.ospeed);
}

static const struct tty_driver driver = {
    .room = room,
    .put = put,
    .start = start,
    .busy = busy,
    .discard = discard,
    .configure = configure,
};

struct tty *uart_tty_init(void)
{
    tty_init(&console_tty, &driver, NULL);
    uart_console_attach(&uart_client);
    return &console_tty;
}
