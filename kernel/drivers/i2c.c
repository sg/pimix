#include "drivers/i2c.h"

#include <errno.h>

#include "core/arch.h"
#include "core/irq.h"
#include "core/sched.h"
#include "hardware/gpio.h"
#include "hardware/i2c.h"

// how many bytes the controller's receive queue holds, and how many reads are asked for
// ahead of the bytes taken out of it, which must leave room for all of them
#define FIFO_DEPTH 16
#define READ_AHEAD 8

#define BUSY 1

struct i2c_bus {
    i2c_hw_t *hw;
    struct mutex lock;
    struct waitq done;
    const uint8_t *w;
    uint8_t *r;
    size_t wn, wpos;
    // reads asked for, and bytes received
    size_t rn, rasked, rpos;
    // BUSY while a transfer is under way, then 0 or what went wrong
    volatile int result;
    // whether the read follows the write with no stop between them
    uint8_t joined;
    i2c_inst_t *inst;
};

static struct i2c_bus buses[2];

// Hands the controller as much of what is left as it will take; called with interrupts
// disabled.
static void feed(struct i2c_bus *bus)
{
    i2c_hw_t *hw = bus->hw;

    while (hw->status & I2C_IC_STATUS_TFNF_BITS) {
        if (bus->wpos < bus->wn) {
            uint32_t cmd = bus->w[bus->wpos++];

            if (bus->wpos == bus->wn && !(bus->joined && bus->rn))
                cmd |= I2C_IC_DATA_CMD_STOP_BITS;
            hw->data_cmd = cmd;
        } else if (bus->rasked < bus->rn && bus->rasked - bus->rpos < READ_AHEAD) {
            uint32_t cmd = I2C_IC_DATA_CMD_CMD_BITS;

            if (bus->joined && bus->wn && !bus->rasked)
                cmd |= I2C_IC_DATA_CMD_RESTART_BITS;
            if (++bus->rasked == bus->rn)
                cmd |= I2C_IC_DATA_CMD_STOP_BITS;
            hw->data_cmd = cmd;
        } else {
            break;
        }
    }
    // the interrupt for room in the queue is wanted only while there is something that could
    // go into it; a read held back for want of room is asked for when a byte arrives
    if (bus->wpos < bus->wn || (bus->rasked < bus->rn && bus->rasked - bus->rpos < READ_AHEAD))
        hw_set_bits(&hw->intr_mask, I2C_IC_INTR_MASK_M_TX_EMPTY_BITS);
    else
        hw_clear_bits(&hw->intr_mask, I2C_IC_INTR_MASK_M_TX_EMPTY_BITS);
}

static void finish(struct i2c_bus *bus, int result)
{
    bus->hw->intr_mask = 0;
    bus->result = result;
    waitq_wake_all(&bus->done);
}

static void interrupt(void *arg)
{
    struct i2c_bus *bus = arg;
    i2c_hw_t *hw = bus->hw;
    uint32_t stat = hw->intr_stat;

    if (bus->result != BUSY) {
        hw->intr_mask = 0;
        return;
    }
    if (stat & I2C_IC_INTR_MASK_M_TX_ABRT_BITS) {
        // an address or a byte that no device acknowledged; the controller has thrown away
        // what was queued, and takes nothing more until the cause has been read
        uint32_t why = hw->tx_abrt_source;

        (void)hw->clr_tx_abrt;
        (void)hw->clr_stop_det;
        finish(bus, (why & I2C_IC_TX_ABRT_SOURCE_ABRT_7B_ADDR_NOACK_BITS) ? -ENXIO : -EIO);
        return;
    }
    if (stat & I2C_IC_INTR_MASK_M_STOP_DET_BITS)
        (void)hw->clr_stop_det;
    while (hw->rxflr && bus->rpos < bus->rn)
        bus->r[bus->rpos++] = (uint8_t)hw->data_cmd;
    feed(bus);
    // Over when everything has gone out and come in and the bus is at rest. The stop between
    // the write and the read is not the end, and the last stop may have been cleared above
    // together with it, so a stop seen is not what is counted on.
    if (bus->wpos == bus->wn && bus->rasked == bus->rn && bus->rpos == bus->rn && !hw->txflr &&
        ((stat & I2C_IC_INTR_MASK_M_STOP_DET_BITS) || !(hw->status & I2C_IC_STATUS_MST_ACTIVITY_BITS)))
        finish(bus, 0);
}

struct i2c_bus *i2c_bus_init(unsigned index, unsigned sda, unsigned scl, unsigned hz)
{
    if (index > 1)
        return NULL;

    struct i2c_bus *bus = &buses[index];
    i2c_inst_t *inst = index ? i2c1 : i2c0;

    bus->hw = inst->hw;
    bus->inst = inst;
    bus->lock = (struct mutex)MUTEX_INIT(bus->lock);
    list_init(&bus->done.tasks);
    bus->result = 0;

    i2c_init(inst, hz);
    bus->hw->intr_mask = 0;
    gpio_set_function(sda, GPIO_FUNC_I2C);
    gpio_set_function(scl, GPIO_FUNC_I2C);
    gpio_pull_up(sda);
    gpio_pull_up(scl);
    if (irq_attach(index ? I2C1_IRQ : I2C0_IRQ, interrupt, bus, index ? "i2c1" : "i2c0") < 0)
        return NULL;
    return bus;
}

void i2c_bus_set_speed(struct i2c_bus *bus, unsigned hz)
{
    mutex_lock(&bus->lock);
    i2c_set_baudrate(bus->inst, hz);
    bus->hw->enable = 0;
    mutex_unlock(&bus->lock);
}

int i2c_exchange(struct i2c_bus *bus, uint8_t addr, const uint8_t *w, size_t wn, uint8_t *r, size_t rn)
{
    return i2c_transfer(bus, addr, w, wn, r, rn, 0);
}

int i2c_transfer(struct i2c_bus *bus, uint8_t addr, const uint8_t *w, size_t wn, uint8_t *r, size_t rn, int joined)
{
    i2c_hw_t *hw = bus->hw;

    if (!wn && !rn)
        return 0;
    mutex_lock(&bus->lock);
    bus->joined = (uint8_t)joined;

    // the address can be changed only while the controller is off
    hw->enable = 0;
    hw->tar = addr;
    hw->enable = 1;

    uint32_t state = irq_save();

    bus->w = w;
    bus->wn = wn;
    bus->wpos = 0;
    bus->r = r;
    bus->rn = rn;
    bus->rasked = bus->rpos = 0;
    bus->result = BUSY;
    (void)hw->clr_intr;
    hw->rx_tl = 0;
    hw->tx_tl = FIFO_DEPTH / 4;
    hw->intr_mask = I2C_IC_INTR_MASK_M_TX_ABRT_BITS | I2C_IC_INTR_MASK_M_STOP_DET_BITS |
                    I2C_IC_INTR_MASK_M_RX_FULL_BITS;
    feed(bus);

    // long enough for every bit at the slowest rate a device here uses, 10 kHz, and then some
    uint32_t limit = MS_TO_TICKS(100 + (wn + rn + 2) * 2);

    while (bus->result == BUSY) {
        if (waitq_sleep(&bus->done, limit) == -ETIMEDOUT && bus->result == BUSY) {
            hw->intr_mask = 0;
            bus->result = -ETIMEDOUT;
        }
    }

    int result = bus->result;

    irq_restore(state);
    if (result) {
        // whatever state the controller was left in, turning it off and on clears it
        hw_set_bits(&hw->enable, I2C_IC_ENABLE_ABORT_BITS);
        ksleep_ms(2);
        hw->enable = 0;
    }
    mutex_unlock(&bus->lock);
    return result;
}
