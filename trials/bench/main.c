// Trial C of PLAN.md: timings, meaningful only on the board, that decide where kernel code and
// data should live and what the LCD and keyboard drivers have to allow for.

#include <string.h>

#include "core/memmap.h"
#include "core/kprintf.h"
#include "drivers/uart.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "hardware/psram.h"
#include "hardware/spi.h"
#include "hardware/structs/qmi.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#include "pico/time.h"

#define PSRAM        ((uint8_t *)0x11000000)
#define MB           (1024u * 1024u)
#define SORT_COUNT   16384u

#define LCD_SCK_PIN  10
#define LCD_MOSI_PIN 11
#define LCD_CS_PIN   13
#define LCD_FRAME    (320u * 320u * 2u)

#define KBD_SDA_PIN  6
#define KBD_SCL_PIN  7
#define KBD_ADDR     0x1f
#define KBD_BAUD     10000

static uint32_t sram_block[SORT_COUNT];

static uint32_t kb_per_s(uint32_t bytes, uint64_t us)
{
    return us ? (uint32_t)((uint64_t)bytes * 1000000u / us / 1024u) : 0;
}

static void fill_random(uint32_t *v, unsigned n)
{
    uint32_t x = 12345;

    for (unsigned i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        v[i] = x;
    }
}

static inline __attribute__((always_inline)) void shell_sort(uint32_t *v, unsigned n)
{
    for (unsigned gap = n / 2; gap; gap /= 2) {
        for (unsigned i = gap; i < n; i++) {
            uint32_t t = v[i];
            unsigned j = i;

            for (; j >= gap && v[j - gap] > t; j -= gap)
                v[j] = v[j - gap];
            v[j] = t;
        }
    }
}

__attribute__((noinline)) static void sort_from_flash(uint32_t *v, unsigned n)
{
    shell_sort(v, n);
}

__attribute__((noinline)) static void __not_in_flash_func(sort_from_sram)(uint32_t *v, unsigned n)
{
    shell_sort(v, n);
}

static void time_sort(const char *code, void (*sort)(uint32_t *, unsigned), const char *data, uint32_t *v)
{
    fill_random(v, SORT_COUNT);
    uint64_t start = time_us_64();
    sort(v, SORT_COUNT);
    kprintf("sort, code in %s, data in %s: %lu us\n", code, data, (unsigned long)(time_us_64() - start));
}

static void memory(void)
{
    uint64_t start;

    start = time_us_64();
    memset(PSRAM, 0x5a, MB);
    kprintf("psram memset: %lu KB/s\n", (unsigned long)kb_per_s(MB, time_us_64() - start));

    start = time_us_64();
    memcpy(PSRAM + 2 * MB, PSRAM, MB);
    kprintf("psram to psram memcpy: %lu KB/s\n", (unsigned long)kb_per_s(MB, time_us_64() - start));

    start = time_us_64();
    for (unsigned i = 0; i < 16; i++)
        memcpy(PSRAM + 4 * MB + i * sizeof sram_block, sram_block, sizeof sram_block);
    kprintf("sram to psram memcpy: %lu KB/s\n", (unsigned long)kb_per_s(16 * sizeof sram_block, time_us_64() - start));

    start = time_us_64();
    for (unsigned i = 0; i < 16; i++)
        memcpy(sram_block, PSRAM + 4 * MB + i * sizeof sram_block, sizeof sram_block);
    kprintf("psram to sram memcpy: %lu KB/s\n", (unsigned long)kb_per_s(16 * sizeof sram_block, time_us_64() - start));

    // every read lands on a different cache line, so this is the cost of a miss
    volatile uint32_t sink = 0;
    uint32_t x = 1;
    start = time_us_64();
    for (unsigned i = 0; i < 4096; i++) {
        x = x * 1664525u + 1013904223u;
        sink += *(uint32_t *)(PSRAM + ((x >> 8) & (4 * MB - 4)));
    }
    kprintf("psram scattered read: %lu ns each\n", (unsigned long)((time_us_64() - start) * 1000u / 4096u));

    time_sort("flash", sort_from_flash, "sram", sram_block);
    time_sort("flash", sort_from_flash, "psram", (uint32_t *)(PSRAM + 6 * MB));
    time_sort("sram", sort_from_sram, "sram", sram_block);
    time_sort("sram", sort_from_sram, "psram", (uint32_t *)(PSRAM + 6 * MB));
}

static void lcd_spi(void)
{
    static const uint32_t rates[] = { 25000000, 50000000, 62500000, 75000000 };

    // the LCD stays deselected, so it ignores what is clocked out
    gpio_init(LCD_CS_PIN);
    gpio_set_dir(LCD_CS_PIN, GPIO_OUT);
    gpio_put(LCD_CS_PIN, 1);
    gpio_set_function(LCD_SCK_PIN, GPIO_FUNC_SPI);
    gpio_set_function(LCD_MOSI_PIN, GPIO_FUNC_SPI);

    kprintf("clk_peri: %lu Hz\n", (unsigned long)clock_get_hz(clk_peri));
    for (unsigned r = 0; r < sizeof rates / sizeof rates[0]; r++) {
        uint32_t actual = spi_init(spi1, rates[r]);
        uint64_t start = time_us_64();

        for (uint32_t sent = 0; sent < LCD_FRAME; sent += sizeof sram_block)
            spi_write_blocking(spi1, (const uint8_t *)sram_block, sizeof sram_block);
        kprintf("lcd spi at %lu Hz (asked %lu): one frame in %lu us\n", (unsigned long)actual,
                (unsigned long)rates[r], (unsigned long)(time_us_64() - start));
        spi_deinit(spi1);
    }
}

static int kbd_read(uint8_t reg, uint8_t reply[2], uint64_t *us)
{
    uint64_t start = time_us_64();
    int n = i2c_write_timeout_us(i2c1, KBD_ADDR, &reg, 1, false, 50000);

    if (n == 1)
        n = i2c_read_timeout_us(i2c1, KBD_ADDR, reply, 2, false, 50000);
    *us = time_us_64() - start;
    return n == 2 ? 0 : -1;
}

static void keyboard(void)
{
    // 0x08 is left out on purpose: reading it resets the machine
    static const struct {
        uint8_t reg;
        const char *name;
    } regs[] = {
        { 0x01, "version" }, { 0x04, "key status" }, { 0x09, "key fifo" },
        { 0x05, "lcd backlight" }, { 0x0a, "keyboard backlight" }, { 0x0b, "battery" },
    };

    i2c_init(i2c1, KBD_BAUD);
    gpio_set_function(KBD_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(KBD_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(KBD_SDA_PIN);
    gpio_pull_up(KBD_SCL_PIN);

    for (unsigned i = 0; i < sizeof regs / sizeof regs[0]; i++) {
        uint8_t reply[2] = { 0, 0 };
        uint64_t us;

        if (kbd_read(regs[i].reg, reply, &us) == 0)
            kprintf("keyboard controller %s (0x%02x): %02x %02x in %lu us\n", regs[i].name,
                    regs[i].reg, reply[0], reply[1], (unsigned long)us);
        else
            kprintf("keyboard controller %s (0x%02x): no reply after %lu us\n", regs[i].name,
                    regs[i].reg, (unsigned long)us);
    }
}

int main(void)
{
    memmap_init();
    uart_console_init();
    // this firmware prints more at once than the log holds, so nothing may be left to send later
    kprintf_wait();
    kprintf("\nbench: start\n");
    kprintf("cpu: RP2350 A%u, clk_sys %lu Hz\n", rp2350_rom_version(), (unsigned long)clock_get_hz(clk_sys));
    if (!psram_is_available())
        kpanic("no PSRAM");
    kprintf("psram: %u KB, qmi m1 timing 0x%08lx, flash m0 timing 0x%08lx\n",
            (unsigned)(psram_get_size() / 1024), (unsigned long)qmi_hw->m[1].timing,
            (unsigned long)qmi_hw->m[0].timing);

    fill_random(sram_block, SORT_COUNT);
    memory();
    lcd_spi();
    keyboard();
    kprintf("bench: done\n");

    for (;;)
        __wfi();
}
