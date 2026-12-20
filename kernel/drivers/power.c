#include "drivers/power.h"

#include "core/arch.h"
#include "core/kprintf.h"
#include "drivers/kbc.h"
#include "hardware/watchdog.h"
#include "pico/bootrom.h"
#include "pimix/abi.h"

void power_stop(int how)
{
    // Only the keyboard's controller can switch the power off, and it is asked first because
    // talking to it needs interrupts. With no controller, or one too old, the machine stops
    // with the power on.
    if (how == PIMIX_REBOOT_POWER_OFF && kbc_power_off() < 0)
        how = PIMIX_REBOOT_HALT;

    (void)irq_save();
    kprintf_wait();
    switch (how) {
    case PIMIX_REBOOT_RESTART:
        kprintf("Restarting.\n");
        watchdog_reboot(0, 0, 0);
        break;
    case PIMIX_REBOOT_BOOTSEL:
        kprintf("Restarting as a USB drive.\n");
        rom_reset_usb_boot(0, 0);
        break;
    case PIMIX_REBOOT_POWER_OFF:
        kprintf("Power off.\n");
        break;
    default:
        kprintf("The system has stopped.\n");
        break;
    }
    for (;;)
        __wfi();
}
