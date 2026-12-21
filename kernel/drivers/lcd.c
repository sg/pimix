// The panel is driven as PicoCalc Lua drives it, which works on the board: the same commands to
// set it up, and a PIO state machine that clocks out one bit a cycle with no gap between bytes.

#include "drivers/lcd.h"

#include "core/kprintf.h"
#include "core/sched.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "hardware/timer.h"

#define PIN_SCK  10
#define PIN_MOSI 11
#define PIN_CS   13
#define PIN_DC   14
#define PIN_RST  15
#define DC_CS    (1u << PIN_DC | 1u << PIN_CS)

// what PicoCalc Lua's state machine gives at 150 MHz
#define LCD_HZ     75000000
// how many lines the panel's memory holds, of which LCD_HEIGHT are seen
#define LCD_MEMORY 480
// the panel needs chip select high for 40 ns between transfers, and this leaves a margin
#define CS_HIGH_NS 100

#define CMD_SLPOUT   0x11
#define CMD_INVON    0x21
#define CMD_DISPON   0x29
#define CMD_CASET    0x2a
#define CMD_RASET    0x2b
#define CMD_RAMWR    0x2c
#define CMD_VSCRDEF  0x33
#define CMD_MADCTL   0x36
#define CMD_VSCSAD   0x37
#define CMD_COLMOD   0x3a
#define CMD_IFMODE   0xb0
#define CMD_FRMCTR1  0xb1
#define CMD_DIC      0xb4
#define CMD_DFC      0xb6
#define CMD_EMS      0xb7
#define CMD_PWR1     0xc0
#define CMD_PWR2     0xc1
#define CMD_VCMPCTL  0xc5
#define CMD_PGC      0xe0
#define CMD_NGC      0xe1
#define CMD_SETIMAGE 0xe9
#define CMD_ADJCTL3  0xf7

// PicoCalc Lua's commands after a reset, each as the number of parameters, the command and the
// parameters, with the scrolling area that the console needs.
static const uint8_t setup[] = {
    15, CMD_PGC, 0x00, 0x03, 0x09, 0x08, 0x16, 0x0a, 0x3f, 0x78, 0x4c, 0x09, 0x0a, 0x08, 0x16, 0x1a, 0x0f,
    15, CMD_NGC, 0x00, 0x16, 0x19, 0x03, 0x0f, 0x05, 0x32, 0x45, 0x46, 0x04, 0x0e, 0x0d, 0x35, 0x37, 0x0f,
    2, CMD_PWR1, 0x17, 0x15,
    1, CMD_PWR2, 0x41,
    3, CMD_VCMPCTL, 0x00, 0x12, 0x80,
    // the panel's colours are in the order blue, green, red, and its columns run right to left
    1, CMD_MADCTL, 0x48,
    // 16 bits a pixel
    1, CMD_COLMOD, 0x55,
    1, CMD_IFMODE, 0x00,
    // 60 frames a second
    2, CMD_FRMCTR1, 0xd0, 0x11,
    // this panel shows colours as they are only with inversion on
    0, CMD_INVON,
    1, CMD_DIC, 0x02,
    3, CMD_DFC, 0x02, 0x02, 0x3b,
    // 16-bit colours are widened to the panel's 18 by repeating their top bits
    1, CMD_EMS, 0xc6,
    1, CMD_SETIMAGE, 0x00,
    4, CMD_ADJCTL3, 0xa9, 0x51, 0x2c, 0x82,
    // the whole of the panel's memory scrolls, with no lines fixed at the top or the bottom
    6, CMD_VSCRDEF, 0, 0, LCD_HEIGHT >> 8, LCD_HEIGHT & 0xff, 0, 0,
};

// out pins, 1 side 0; nop side 1: the panel takes each bit as the clock rises
static uint16_t program_code[2];
static const struct pio_program program = { .instructions = program_code, .length = 2, .origin = -1 };

static PIO pio;
static uint sm;
// the line of the panel's memory that is at the top of the screen
static unsigned origin;
static uint32_t cs_high_cycles;

// Waits until the last bit has gone, which is when the state machine stalls for want of more.
static void wait_idle(void)
{
    uint32_t stalled = 1u << (PIO_FDEBUG_TXSTALL_LSB + sm);

    pio->fdebug = stalled;
    while (!(pio->fdebug & stalled))
        ;
}

static void put(uint8_t byte)
{
    while (pio_sm_is_tx_fifo_full(pio, sm))
        ;
    pio->txf[sm] = (uint32_t)byte << 24;
}

static void put_pixel(uint16_t colour)
{
    put((uint8_t)(colour >> 8));
    put((uint8_t)colour);
}

// With the code in the cache, the next transfer would otherwise start under 30 ns later, and
// the panel would garble it.
static void deselect(void)
{
    wait_idle();
    gpio_put_masked(DC_CS, 1u << PIN_CS);
    busy_wait_at_least_cycles(cs_high_cycles);
}

static void command(uint8_t cmd, const uint8_t *args, unsigned n)
{
    gpio_put_masked(DC_CS, 0);
    put(cmd);
    if (n) {
        wait_idle();
        gpio_put(PIN_DC, 1);
        while (n--)
            put(*args++);
    }
    deselect();
}

// Has the pixels that follow go to a rectangle of the panel's memory, row by row, until
// deselect().
static void window(unsigned x, unsigned line, unsigned w, unsigned h)
{
    unsigned x1 = x + w - 1, y1 = line + h - 1;
    uint8_t cols[4] = { (uint8_t)(x >> 8), (uint8_t)x, (uint8_t)(x1 >> 8), (uint8_t)x1 };
    uint8_t rows[4] = { (uint8_t)(line >> 8), (uint8_t)line, (uint8_t)(y1 >> 8), (uint8_t)y1 };

    command(CMD_CASET, cols, 4);
    command(CMD_RASET, rows, 4);
    command(CMD_RAMWR, NULL, 0);
    // PicoCalc Lua waits this long before the pixels
    busy_wait_us(1);
    gpio_put_masked(DC_CS, 1u << PIN_DC);
}

static void fill_lines(unsigned x, unsigned line, unsigned w, unsigned h, uint16_t colour)
{
    window(x, line, w, h);
    for (unsigned i = w * h; i; i--)
        put_pixel(colour);
    deselect();
}

static void draw_lines(unsigned x, unsigned line, unsigned w, unsigned h, const uint16_t *pixels)
{
    window(x, line, w, h);
    for (unsigned i = w * h; i; i--)
        put_pixel(*pixels++);
    deselect();
}

void lcd_fill(unsigned x, unsigned y, unsigned w, unsigned h, uint16_t colour)
{
    if (!w || !h || x + w > LCD_WIDTH || y + h > LCD_HEIGHT)
        return;

    // a rectangle that runs off the end of the panel's memory goes on at its start
    unsigned line = (origin + y) % LCD_MEMORY;
    unsigned first = h < LCD_MEMORY - line ? h : LCD_MEMORY - line;

    fill_lines(x, line, w, first, colour);
    if (first < h)
        fill_lines(x, 0, w, h - first, colour);
}

void lcd_draw(unsigned x, unsigned y, unsigned w, unsigned h, const uint16_t *pixels)
{
    if (!w || !h || x + w > LCD_WIDTH || y + h > LCD_HEIGHT)
        return;

    unsigned line = (origin + y) % LCD_MEMORY;
    unsigned first = h < LCD_MEMORY - line ? h : LCD_MEMORY - line;

    draw_lines(x, line, w, first, pixels);
    if (first < h)
        draw_lines(x, 0, w, h - first, pixels + w * first);
}

static void show_from(unsigned line)
{
    uint8_t start[2] = { (uint8_t)(line >> 8), (uint8_t)line };

    origin = line;
    command(CMD_VSCSAD, start, 2);
}

void lcd_scroll(int lines)
{
    show_from((unsigned)((int)origin + lines % LCD_MEMORY + LCD_MEMORY) % LCD_MEMORY);
}

void lcd_scroll_reset(void)
{
    show_from(0);
}

void lcd_recover(void)
{
    deselect();
}

void lcd_init(void)
{
    uint offset;

    cs_high_cycles = (uint32_t)((uint64_t)clock_get_hz(clk_sys) * CS_HIGH_NS / 1000000000u) + 1;
    program_code[0] = (uint16_t)(pio_encode_out(pio_pins, 1) | pio_encode_sideset(1, 0));
    program_code[1] = (uint16_t)(pio_encode_nop() | pio_encode_sideset(1, 1));
    if (!pio_claim_free_sm_and_add_program_for_gpio_range(&program, &pio, &sm, &offset, PIN_SCK, 2, true))
        kpanic("lcd: no PIO state machine is free");

    pio_sm_config c = pio_get_default_sm_config();
    float div = (float)clock_get_hz(clk_sys) / (2.0f * LCD_HZ);

    sm_config_set_wrap(&c, offset, offset + program.length - 1);
    sm_config_set_sideset(&c, 1, false, false);
    sm_config_set_sideset_pins(&c, PIN_SCK);
    sm_config_set_out_pins(&c, PIN_MOSI, 1);
    sm_config_set_out_shift(&c, false, true, 8);
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);
    sm_config_set_clkdiv(&c, div < 1.0f ? 1.0f : div);
    pio_sm_set_pins_with_mask(pio, sm, 0, 1u << PIN_SCK | 1u << PIN_MOSI);
    pio_sm_set_pindirs_with_mask(pio, sm, 1u << PIN_SCK | 1u << PIN_MOSI, 1u << PIN_SCK | 1u << PIN_MOSI);
    pio_gpio_init(pio, PIN_SCK);
    pio_gpio_init(pio, PIN_MOSI);
    pio_sm_init(pio, sm, offset, &c);
    pio_sm_set_enabled(pio, sm, true);

    for (unsigned pin = PIN_CS; pin <= PIN_RST; pin++) {
        gpio_init(pin);
        gpio_put(pin, 1);
        gpio_set_dir(pin, GPIO_OUT);
    }
    gpio_put(PIN_RST, 0);
    busy_wait_us(20);
    gpio_put(PIN_RST, 1);
    // the panel takes no command for 5 ms after a reset, and none to wake it for 120 ms
    ksleep_ms(120);
    for (const uint8_t *p = setup; p < setup + sizeof setup; p += p[0] + 2)
        command(p[1], p + 2, p[0]);
    command(CMD_SLPOUT, NULL, 0);
    ksleep_ms(10);

    // what is in the panel's memory at power-on is noise, and all of it can scroll into view
    show_from(0);
    fill_lines(0, 0, LCD_WIDTH, LCD_MEMORY, 0);
    command(CMD_DISPON, NULL, 0);
}
