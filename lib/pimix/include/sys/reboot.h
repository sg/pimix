#ifndef PIMIX_SYS_REBOOT_H
#define PIMIX_SYS_REBOOT_H

#include <pimix/abi.h>

#define RB_AUTOBOOT    PIMIX_REBOOT_RESTART
#define RB_HALT_SYSTEM PIMIX_REBOOT_HALT
#define RB_POWER_OFF   PIMIX_REBOOT_POWER_OFF
// Pimix's own: starts the board as the USB drive that a new system is copied to.
#define RB_BOOTSEL     PIMIX_REBOOT_BOOTSEL

// Stops the machine at once, without telling the programs that are running; init is what
// does that first, when it is sent a signal (see init's source for which).
int reboot(int how);

#endif
