#include "drivers/uart.h"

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

// The next byte to send, or -1 if the log has no more; interrupts must be disabled.
static int next_byte(void)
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

// Fills the transmit FIFO from the log; interrupts must be disabled.
static void pump(void)
{
    uart_hw_t *hw = uart_get_hw(CONSOLE_UART);

    while (!(hw->fr & UART_UARTFR_TXFF_BITS)) {
        int c = next_byte();

        if (c < 0) {
            hw_clear_bits(&hw->imsc, UART_UARTIMSC_TXIM_BITS);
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
    (void)arg;
    uart_console_kick();
}

void uart_console_init(void)
{
    uart_init(CONSOLE_UART, CONSOLE_BAUD);
    gpio_set_function(CONSOLE_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(CONSOLE_RX_PIN, GPIO_FUNC_UART);
    irq_attach(CONSOLE_IRQ, console_interrupt, NULL, "uart0");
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

    while ((c = next_byte()) >= 0) {
        while (hw->fr & UART_UARTFR_TXFF_BITS)
            ;
        hw->dr = (uint32_t)c;
    }
    irq_restore(state);
}
