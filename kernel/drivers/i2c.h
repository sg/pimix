#ifndef PIMIX_DRIVERS_I2C_H
#define PIMIX_DRIVERS_I2C_H

#include <stddef.h>
#include <stdint.h>

// An I2C bus of which the RP2350 is the master. A transfer is driven from the bus's interrupt
// while the task that asked for it sleeps, because at the speeds of some devices one byte
// takes a millisecond.
struct i2c_bus;

// Sets up controller 0 or 1 on the two pins at about hz bits a second; NULL if index is
// neither or the controller's interrupt is taken.
struct i2c_bus *i2c_bus_init(unsigned index, unsigned sda, unsigned scl, unsigned hz);

// Writes wn bytes to the device at addr, ends that with a stop, then reads rn bytes from it
// and ends with another stop; either part is left out if its count is 0. Returns 0, -ENXIO if
// the device did not answer, -EIO if the transfer was cut short, or -ETIMEDOUT. Must be
// called from a task; one transfer at a time is made on a bus, the others wait.
int i2c_exchange(struct i2c_bus *bus, uint8_t addr, const uint8_t *w, size_t wn, uint8_t *r, size_t rn);
// The same, and if joined is set the read follows the write with a new start and no stop,
// which is how most devices are asked for one of their registers.
int i2c_transfer(struct i2c_bus *bus, uint8_t addr, const uint8_t *w, size_t wn, uint8_t *r, size_t rn, int joined);
void i2c_bus_set_speed(struct i2c_bus *bus, unsigned hz);

#endif
