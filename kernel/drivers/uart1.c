// The second serial port, /dev/ttyS1: UART1 on two pins of the PicoCalc's header, for
// whatever is wired to them. Unlike the console's it is nothing until a program opens it.

#include <errno.h>

#include "core/arch.h"
#include "core/irq.h"
#include "core/sched.h"
#include "drivers/pins.h"
#include "drivers/uart.h"
#include "hardware/gpio.h"
#include "hardware/uart.h"
#include "tty/tty.h"

#define OWNER    "ttyS1"
#define PIN_TX   4
#define PIN_RX   5
#define OUT_SIZE 1024

static const unsigned char port_pins[] = { PIN_TX, PIN_RX };
static struct tty port;
// what has been written and not yet handed to the UART, oldest at head
static uint8_t out[OUT_SIZE];
static unsigned out_head, out_count;
static uint8_t is_open;

// Fills the transmit FIFO; interrupts must be disabled.
static void pump(void)
{
    uart_hw_t *hw = uart_get_hw(uart1);

    while (!(hw->fr & UART_UARTFR_TXFF_BITS)) {
        if (!out_count || port.stopped) {
            hw_clear_bits(&hw->imsc, UART_UARTIMSC_TXIM_BITS);
            tty_output_ready(&port);
            return;
        }
        hw->dr = out[out_head];
        out_head = (out_head + 1) % OUT_SIZE;
        // writers that found the queue full are woken once there is room worth waking for
        if (--out_count == OUT_SIZE / 2)
            tty_output_ready(&port);
    }
    // The UART interrupts only when a FIFO that was filled past half drains back to half, so
    // the FIFO is filled here before the interrupt is asked for.
    hw_set_bits(&hw->imsc, UART_UARTIMSC_TXIM_BITS);
}

static void interrupt(void *arg)
{
    uart_hw_t *hw = uart_get_hw(uart1);

    (void)arg;
    if (!is_open)
        return;
    while (!(hw->fr & UART_UARTFR_RXFE_BITS)) {
        uint32_t data = hw->dr;

        // a byte that arrived damaged is not passed on as if it had been sent
        if (!(data & (UART_UARTDR_FE_BITS | UART_UARTDR_PE_BITS | UART_UARTDR_BE_BITS)))
            tty_input(&port, (uint8_t)data);
    }
    pump();
}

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
    uint32_t state = irq_save();

    (void)tty;
    if (is_open)
        pump();
    irq_restore(state);
}

static int busy(struct tty *tty)
{
    (void)tty;
    return is_open && (out_count || !(uart_get_hw(uart1)->fr & UART_UARTFR_TXFE_BITS));
}

static void discard(struct tty *tty)
{
    out_count = 0;
    tty_output_ready(tty);
}

static int speed_of(const struct tty *tty)
{
    if (tty->termios.ispeed != tty->termios.ospeed || tty->termios.ospeed < UART_SPEED_MIN ||
        tty->termios.ospeed > UART_SPEED_MAX)
        return -EINVAL;
    return (int)tty->termios.ospeed;
}

static int configure(struct tty *tty)
{
    int speed = speed_of(tty);

    if (speed < 0)
        return speed;
    if (is_open) {
        uart_tx_wait_blocking(uart1);
        uart_set_baudrate(uart1, (uint)speed);
    }
    return 0;
}

static int open(struct tty *tty)
{
    int err = pins_claim(port_pins, sizeof port_pins, OWNER);

    if (err)
        return err;
    uart_init(uart1, (uint)speed_of(tty));
    gpio_set_function(PIN_TX, GPIO_FUNC_UART);
    gpio_set_function(PIN_RX, GPIO_FUNC_UART);
    // a receive pin with nothing wired to it would otherwise pick up noise as bytes
    gpio_pull_up(PIN_RX);

    uint32_t state = irq_save();

    out_head = out_count = 0;
    is_open = 1;
    // the second of these reports bytes that have sat in the FIFO for a few character times
    hw_set_bits(&uart_get_hw(uart1)->imsc, UART_UARTIMSC_RXIM_BITS | UART_UARTIMSC_RTIM_BITS);
    irq_restore(state);
    return 0;
}

static void close(struct tty *tty)
{
    // what was written goes out first, for as long as a second, unless it is being held back
    for (unsigned tick = 0; tick < HZ && busy(tty) && !tty->stopped; tick++)
        ksleep_ms(10);

    uint32_t state = irq_save();

    is_open = 0;
    out_count = 0;
    uart_get_hw(uart1)->imsc = 0;
    irq_restore(state);
    uart_deinit(uart1);
    gpio_deinit(PIN_TX);
    gpio_deinit(PIN_RX);
    pins_release(port_pins, sizeof port_pins, OWNER);
}

static const struct tty_driver driver = {
    .room = room,
    .put = put,
    .start = start,
    .busy = busy,
    .discard = discard,
    .open = open,
    .close = close,
    .configure = configure,
};

int uart1_init(void)
{
    int err;

    tty_init(&port, &driver, NULL);
    // nothing answers at the other end as a person would, so nothing is echoed or made into lines
    port.termios.lflag = 0;
    port.termios.iflag = 0;
    port.termios.oflag = 0;
    err = irq_attach(UART1_IRQ, interrupt, NULL, "uart1");
    if (err)
        return err;
    return tty_register(&port, "ttyS1");
}
