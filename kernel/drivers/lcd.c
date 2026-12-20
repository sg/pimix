#include "drivers/lcd.h"

#include "core/sched.h"
#include "hardware/gpio.h"
#include "hardware/spi.h"

#define PIN_SCK  10
#define PIN_MOSI 11
#define PIN_MISO 12
#define PIN_CS   13
#define PIN_DC   14
#define PIN_RST  15

// the fastest of the rates a 150 MHz clock gives that the panel takes
#define LCD_HZ     75000000
// how many lines the panel's memory holds, of which LCD_HEIGHT are seen
#define LCD_MEMORY 480

#define CMD_SWRESET 0x01
#define CMD_SLPOUT  0x11
#define CMD_INVON   0x21
#define CMD_DISPON  0x29
#define CMD_CASET   0x2a
#define CMD_RASET   0x2b
#define CMD_RAMWR   0x2c
#define CMD_VSCRDEF 0x33
#define CMD_MADCTL  0x36
#define CMD_VSCSAD  0x37
#define CMD_COLMOD  0x3a
#define CMD_EMS     0xb7

// the line of the panel's memory that is at the top of the screen
static unsigned origin;

static void command(uint8_t cmd, const uint8_t *args, unsigned n)
{
    gpio_put(PIN_DC, 0);
    gpio_put(PIN_CS, 0);
    spi_write_blocking(spi1, &cmd, 1);
    if (n) {
        gpio_put(PIN_DC, 1);
        spi_write_blocking(spi1, args, n);
    }
    gpio_put(PIN_CS, 1);
}

// Has the pixels that follow go to a rectangle of the panel's memory, row by row.
static void window(unsigned x, unsigned line, unsigned w, unsigned h)
{
    unsigned x1 = x + w - 1, y1 = line + h - 1;
    uint8_t cols[4] = { (uint8_t)(x >> 8), (uint8_t)x, (uint8_t)(x1 >> 8), (uint8_t)x1 };
    uint8_t rows[4] = { (uint8_t)(line >> 8), (uint8_t)line, (uint8_t)(y1 >> 8), (uint8_t)y1 };

    command(CMD_CASET, cols, 4);
    command(CMD_RASET, rows, 4);
    command(CMD_RAMWR, NULL, 0);
}

// Pixels go as 16-bit words: the SPI block pauses between words, and with words of 8 bits a
// pixel would take half as long again.
static void pixels_begin(void)
{
    spi_set_format(spi1, 16, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
    gpio_put(PIN_DC, 1);
    gpio_put(PIN_CS, 0);
}

static void pixels_end(void)
{
    gpio_put(PIN_CS, 1);
    spi_set_format(spi1, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
}

static void fill_lines(unsigned x, unsigned line, unsigned w, unsigned h, uint16_t colour)
{
    static uint16_t row[LCD_WIDTH];

    for (unsigned i = 0; i < w; i++)
        row[i] = colour;
    window(x, line, w, h);
    pixels_begin();
    for (unsigned i = 0; i < h; i++)
        spi_write16_blocking(spi1, row, w);
    pixels_end();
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

    window(x, line, w, first);
    pixels_begin();
    spi_write16_blocking(spi1, pixels, w * first);
    pixels_end();
    if (first < h) {
        window(x, 0, w, h - first);
        pixels_begin();
        spi_write16_blocking(spi1, pixels + w * first, w * (h - first));
        pixels_end();
    }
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
    while (spi_is_busy(spi1))
        ;
    gpio_put(PIN_CS, 1);
    spi_set_format(spi1, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
}

void lcd_init(void)
{
    // the whole of the panel's memory scrolls, with no lines fixed at the top or the bottom
    static const uint8_t scrolling[6] = { 0, 0, LCD_HEIGHT >> 8, LCD_HEIGHT & 0xff, 0, 0 };
    // 16 bits a pixel
    static const uint8_t colmod = 0x55;
    // the panel's colours are in the order blue, green, red, and its columns run right to left
    static const uint8_t madctl = 0x48;
    // 16-bit colours are widened to the panel's 18 by repeating their top bits
    static const uint8_t ems = 0xc6;

    spi_init(spi1, LCD_HZ);
    gpio_set_function(PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(PIN_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(PIN_MISO, GPIO_FUNC_SPI);
    for (unsigned pin = PIN_CS; pin <= PIN_RST; pin++) {
        gpio_init(pin);
        gpio_put(pin, 1);
        gpio_set_dir(pin, GPIO_OUT);
    }

    gpio_put(PIN_RST, 0);
    ksleep_ms(10);
    gpio_put(PIN_RST, 1);
    // the panel takes no command for 5 ms after a reset, and none to wake it for 120 ms
    ksleep_ms(120);
    command(CMD_SWRESET, NULL, 0);
    ksleep_ms(10);
    command(CMD_COLMOD, &colmod, 1);
    command(CMD_MADCTL, &madctl, 1);
    // this panel shows colours as they are only with inversion on
    command(CMD_INVON, NULL, 0);
    command(CMD_EMS, &ems, 1);
    command(CMD_VSCRDEF, scrolling, 6);
    command(CMD_SLPOUT, NULL, 0);
    ksleep_ms(10);

    // what is in the panel's memory at power-on is noise, and all of it can scroll into view
    show_from(0);
    fill_lines(0, 0, LCD_WIDTH, LCD_MEMORY, 0);
    command(CMD_DISPON, NULL, 0);
}
