#include "core/banner.h"

#include "board.h"
#include "core/kprintf.h"
#include "core/memmap.h"
#include "hardware/clocks.h"
#include "hardware/structs/qmi.h"
#include "pico/platform.h"

static void rule(void)
{
    kprintf_console("\033[97m----------------------------------------\033[m\n");
}

void banner_print(const char *name)
{
    static const char *const widths[] = { "serial", "dual", "quad", "?" };
    uint32_t mhz = clock_get_hz(clk_sys) / 1000000;

    kprintf("\n");
    rule();
    kprintf_console(" \033[96m");
    kprintf("Pimix %s%s", name, PIMIX_VERSION);
    kprintf_console("\033[m");
    kprintf("\n");
    kprintf_console(" Copyright 2026\n Steve Gibson <steve@stevegibson.com>\n");
    rule();
    kprintf_console("\n");
    // the ROM version tells A3 from A4, which rp2350_chip_version() reports as the same number
    kprintf("cpu: RP2350 A%u at %lu MHz\n", rp2350_rom_version(), (unsigned long)mhz);

    // Code runs straight from flash, so how flash is read sets the cost of every instruction
    // that is not in the cache.
    for (unsigned chip = 0; chip < (BOARD_PSRAM ? 2 : 1); chip++) {
        uint32_t format = qmi_hw->m[chip].rfmt, timing = qmi_hw->m[chip].timing;
        uint32_t divisor = (timing & QMI_M0_TIMING_CLKDIV_BITS) >> QMI_M0_TIMING_CLKDIV_LSB;

        kprintf("%s: %s read, command %02lx, %lu MHz\n", chip ? "psram bus" : "flash",
                widths[(format & QMI_M0_RFMT_DATA_WIDTH_BITS) >> QMI_M0_RFMT_DATA_WIDTH_LSB],
                (unsigned long)(qmi_hw->m[chip].rcmd & QMI_M0_RCMD_PREFIX_BITS),
                (unsigned long)(mhz / (divisor ? divisor : 256)));
    }

    if (!pool_size)
        kpanic("no PSRAM found; this image is for the Pimoroni Pico Plus 2 W");
    kprintf(BOARD_PSRAM ? "psram: %u KB\n" : "sram: %u KB for programs\n", (unsigned)(pool_size / 1024));
}
