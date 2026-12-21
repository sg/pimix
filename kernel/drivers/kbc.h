#ifndef PIMIX_DRIVERS_KBC_H
#define PIMIX_DRIVERS_KBC_H

#include <stdint.h>

// The PicoCalc's keyboard controller, an STM32 on the mainboard that the RP2350 reaches over
// I2C. It scans the keys into a queue, sets the two backlights, measures the battery and
// can switch the power off. Every function here sleeps for the few milliseconds a transfer
// takes, so none may be called from an interrupt handler.

#define KBC_REG_VERSION   0x01
#define KBC_REG_BACKLIGHT 0x05
#define KBC_REG_KEY       0x09
#define KBC_REG_KBDLIGHT  0x0a
#define KBC_REG_BATTERY   0x0b
#define KBC_REG_POWER_OFF 0x0e

// what the controller says of a key
#define KBC_KEY_PRESSED  1
#define KBC_KEY_HELD     2
#define KBC_KEY_RELEASED 3

// Finds the controller and makes /dev/backlight, /dev/kbdlight and /dev/battery; -ENXIO if
// there is none, as on a bare Pico board, after trying for three seconds.
int kbc_init(void);
// The two bytes the controller answers a register's number with; for the key queue they are
// what happened and to which key, for the others the second is the register's value.
int kbc_read(uint8_t reg, uint8_t reply[2]);
int kbc_write(uint8_t reg, uint8_t value);
// The controller's firmware version, as 0x16 for 1.6; 0 for clockworkpi's 1.4 and older.
unsigned kbc_version(void);
// Has the controller cut the power a second later, or six on clockworkpi's firmware, which makes
// any shorter delay six; that gives the caller time to say so. -ENOTSUP if its firmware is too old.
int kbc_power_off(void);

// Starts the task that takes keys from the controller and types them at the console.
void keyboard_init(void);

#endif
