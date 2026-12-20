#ifndef PIMIX_DRIVERS_POWER_H
#define PIMIX_DRIVERS_POWER_H

// Stops the machine in one of the ways reboot() can be asked for (PIMIX_REBOOT_*), at once:
// nothing is told to the programs that are running, which is for init to have done. Must be
// called from a task.
void power_stop(int how) __attribute__((noreturn));

#endif
