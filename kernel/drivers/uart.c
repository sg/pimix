#include "drivers/uart.h"

#include <errno.h>

#include "core/arch.h"
#include "core/irq.h"
#include "core/kprintf.h"
#include "hardware/gpio.h"
#include "hardware/uart.h"

#define CONSOLE_UART   uart0
#define CONSOLE_IRQ    UART0_IRQ
#define CONSOLE_BAUD   115200
#define CONSOLE_TX_PIN 0
#define CONSOLE_RX_PIN 1

static int held_lf, cr_sent;
static const struct uart_client *client;

// The next byte of the log to send, or -1 if it has no more; interrupts must be disabled.
static int next_log_byte(void)
{
    int c = held_lf ? '\n' : klog_console_getc();

    held_lf = 0;
    // a terminal program on the USB-C port needs CR before LF to return to column 0
    if (c == '\n' && !cr_sent) {
        held_lf = cr_sent = 1;
        return '\r';
    }
    cr_sent = 0;
    return c;
}

// Fills the transmit FIFO, with the kernel's messages before anything else; interrupts must
// be disabled.
static void pump(void)
{
    uart_hw_t *hw = uart_get_hw(CONSOLE_UART);

    while (!(hw->fr & UART_UARTFR_TXFF_BITS)) {
        int c = next_log_byte();

        if (c < 0 && client)
            c = client->next();
        if (c < 0) {
            hw_clear_bits(&hw->imsc, UART_UARTIMSC_TXIM_BITS);
            if (client)
                client->sent();
            return;
        }
        hw->dr = (uint32_t)c;
    }
    // The UART interrupts only when a FIFO that was filled past half drains back to half, so
    // the FIFO is filled here before the interrupt is asked for.
    hw_set_bits(&hw->imsc, UART_UARTIMSC_TXIM_BITS);
}

static void console_interrupt(void *arg)
{
    uart_hw_t *hw = uart_get_hw(CONSOLE_UART);

    (void)arg;
    while (client && !(hw->fr & UART_UARTFR_RXFE_BITS)) {
        uint32_t data = hw->dr;

        // a byte that arrived damaged is not passed on as if it had been typed
        if (!(data & (UART_UARTDR_FE_BITS | UART_UARTDR_PE_BITS | UART_UARTDR_BE_BITS)))
            client->received((uint8_t)data);
    }
    uart_console_kick();
}

void uart_console_attach(const struct uart_client *c)
{
    uart_hw_t *hw = uart_get_hw(CONSOLE_UART);
    uint32_t state = irq_save();

    client = c;
    // the second of these reports bytes that have sat in the FIFO for a few character times,
    // which is how single keystrokes arrive
    hw_set_bits(&hw->imsc, UART_UARTIMSC_RXIM_BITS | UART_UARTIMSC_RTIM_BITS);
    irq_restore(state);
}

int uart_console_sending(void)
{
    return !(uart_get_hw(CONSOLE_UART)->fr & UART_UARTFR_TXFE_BITS);
}

void uart_console_init(void)
{
    uart_init(CONSOLE_UART, CONSOLE_BAUD);
    gpio_set_function(CONSOLE_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(CONSOLE_RX_PIN, GPIO_FUNC_UART);
    irq_attach(CONSOLE_IRQ, console_interrupt, NULL, "uart0");
}

int uart_console_set_speed(unsigned bits_per_second)
{
    if (bits_per_second < UART_SPEED_MIN || bits_per_second > UART_SPEED_MAX)
        return -EINVAL;
    // what is in the UART goes out at the speed it was written for
    uart_tx_wait_blocking(CONSOLE_UART);
    uart_set_baudrate(CONSOLE_UART, bits_per_second);
    return 0;
}

void uart_console_kick(void)
{
    // a fault handler can print while the interrupt handler is in pump()
    uint32_t state = irq_save();

    pump();
    irq_restore(state);
}

void uart_console_flush(void)
{
    uart_hw_t *hw = uart_get_hw(CONSOLE_UART);
    uint32_t state = irq_save();
    int c;

    while ((c = next_log_byte()) >= 0) {
        while (hw->fr & UART_UARTFR_TXFF_BITS)
            ;
        hw->dr = (uint32_t)c;
    }
    irq_restore(state);
}
