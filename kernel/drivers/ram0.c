// The PSRAM on the PicoCalc's mainboard, 8 MB, as the block device /dev/ram0. It keeps what
// is written to it for as long as the PicoCalc has power, a restart included.
//
// The chip is on ordinary pins, three of which are also on the header (2, 3 and 21), so the
// driver has those only while the device is open or mounted, or the kernel uses the part of the
// chip that the device leaves out. It talks to the chip one bit at
// a time, which leaves the chip's other two data pins, 4 and 5 of the header, to other uses.
//
// The chip cannot be kept selected for more than 8 microseconds, because it refreshes its
// memory only between commands. A command here moves 16 bytes, which takes a little over
// half of that, so a sector is 32 commands, each made with interrupts held off and from code
// in RAM so that nothing stretches it.

#include "drivers/ram0.h"

#include <errno.h>
#include <string.h>

#include "block/block.h"
#include "board.h"
#include "core/arch.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "drivers/pins.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "hardware/timer.h"
#include "pico/platform.h"

#define OWNER     "ram0"
#define PIN_SI    2
#define PIN_SO    3
#define PIN_SIO2  4
#define PIN_SIO3  5
#define PIN_CS    20
#define PIN_SCK   21

#define BYTES       (8u << 20)
#define DISK_BYTES  (BYTES - BOARD_RAM0_SYSTEM)
#define BURST       16u
#define BURST_WORDS (BURST / 4)
// the chip's clock, which is half the state machine's
#define CLOCK_HZ    37500000u

#define CMD_READ       0x0bu
#define CMD_WRITE      0x02u
#define CMD_RESET_ARM  0x66u
#define CMD_RESET      0x99u
#define CMD_ID         0x9fu
#define CMD_LEAVE_QUAD 0xf5u

// how many times a wait for the state machine looks before giving the chip up
#define PATIENCE 100000u
// half a clock, in cycles of the processor, when the chip is clocked by hand
#define HAND_CYCLES 8u

// The pins that come and go with use; the chip's select line is the driver's always.
static const unsigned char shared_pins[] = { PIN_SI, PIN_SO, PIN_SCK };
static PIO pio;
static uint sm, offset;
static struct blockdev disk;
static volatile uint8_t running;

// Side-set is the select line (low to select) and above it the clock. The first word of a
// transfer is the number of bits to send less one and the number to receive; the bits to send
// follow, the first in the top of each word. A bit is taken by the chip as the clock rises and
// given by it as the clock falls.
//
// Both numbers must be multiples of 32. The state machine takes its next word by itself when
// it has used up the last, and only then, so bits left over from one transfer would be taken
// for the start of the next.
static uint16_t program_code[9];
static const struct pio_program program = { .instructions = program_code, .length = 9, .origin = -1 };

#define SIDE(select_and_clock) pio_encode_sideset(2, select_and_clock)
#define IDLE     1u
#define LOW      0u
#define HIGH     2u

static void assemble(void)
{
    // the extra cycles make the time between two commands the 50 ns the chip asks for
    program_code[0] = (uint16_t)(pio_encode_out(pio_x, 16) | SIDE(IDLE) | pio_encode_delay(2));
    program_code[1] = (uint16_t)(pio_encode_out(pio_y, 16) | SIDE(IDLE));
    program_code[2] = (uint16_t)(pio_encode_out(pio_pins, 1) | SIDE(LOW));
    program_code[3] = (uint16_t)(pio_encode_jmp_x_dec(2) | SIDE(HIGH));
    program_code[4] = (uint16_t)(pio_encode_jmp_not_y(0) | SIDE(LOW));
    program_code[5] = (uint16_t)(pio_encode_nop() | SIDE(HIGH));
    program_code[6] = (uint16_t)(pio_encode_jmp_y_dec(7) | SIDE(LOW));
    // The state machine sees a pin as it was two cycles of the processor's clock earlier, and
    // the chip takes most of another cycle to change its output after the clock falls. So a
    // bit is read a whole clock after the fall that brought it out, when the fall for the
    // next bit has been made and has not yet shown.
    program_code[7] = (uint16_t)(pio_encode_in(pio_pins, 1) | SIDE(HIGH));
    program_code[8] = (uint16_t)(pio_encode_jmp_y_dec(7) | SIDE(LOW));
}

static inline int send(uint32_t word)
{
    for (unsigned tries = 0; pio_sm_is_tx_fifo_full(pio, sm); tries++)
        if (tries == PATIENCE)
            return -EIO;
    pio_sm_put(pio, sm, word);
    return 0;
}

static inline int receive(uint32_t *word)
{
    for (unsigned tries = 0; pio_sm_is_rx_fifo_empty(pio, sm); tries++)
        if (tries == PATIENCE)
            return -EIO;
    *word = pio_sm_get(pio, sm);
    return 0;
}

// One command to the chip: bits to send from the top of the words given, then words to
// receive. Interrupts are held off from the first word to the last.
static int __not_in_flash_func(transfer)(const uint32_t *out, unsigned out_bits, uint32_t *in, unsigned in_words)
{
    uint32_t state = irq_save();
    // looked at here because the task that gives up the chip can run between two commands of another
    int err = running ? send((out_bits - 1) << 16 | in_words * 32) : -EIO;

    for (unsigned i = 0; !err && i < (out_bits + 31) / 32; i++)
        err = send(out[i]);
    for (unsigned i = 0; !err && i < in_words; i++)
        err = receive(&in[i]);
    irq_restore(state);
    return err;
}

// Waits until the state machine has nothing left to send, so that the chip is not selected.
static void settle(void)
{
    for (unsigned tries = 0; tries < PATIENCE; tries++)
        if (pio_sm_is_tx_fifo_empty(pio, sm) && pio_sm_get_pc(pio, sm) == offset)
            break;
}

static int load(uint32_t address, void *buf, size_t n)
{
    uint8_t *to = buf;

    for (uint32_t end = address + n; address < end; address += BURST) {
        // The chip answers after eight clocks, which are the first byte received here; the
        // three bytes after the sixteen make the count a whole number of words.
        uint32_t out = CMD_READ << 24 | address, in[BURST_WORDS + 1];
        int err = transfer(&out, 32, in, BURST_WORDS + 1);

        if (err)
            return err;
        for (unsigned i = 0; i <= BURST_WORDS; i++)
            in[i] = __builtin_bswap32(in[i]);
        memcpy(to, (const uint8_t *)in + 1, BURST);
        to += BURST;
    }
    return 0;
}

static int store(uint32_t address, const void *buf, size_t n)
{
    const uint8_t *from = buf;

    for (uint32_t end = address + n; address < end; address += BURST) {
        uint32_t out[1 + BURST_WORDS];
        int err;

        out[0] = CMD_WRITE << 24 | address;
        memcpy(&out[1], from, BURST);
        for (unsigned i = 1; i <= BURST_WORDS; i++)
            out[i] = __builtin_bswap32(out[i]);
        err = transfer(out, 32 + BURST * 8, NULL, 0);
        if (err)
            return err;
        from += BURST;
    }
    return 0;
}

static int ram0_read(struct blockdev *dev, uint32_t sector, uint32_t count, void *buf)
{
    (void)dev;
    return load(sector * SECTOR_SIZE, buf, count * SECTOR_SIZE);
}

static int ram0_write(struct blockdev *dev, uint32_t sector, uint32_t count, const void *buf)
{
    (void)dev;
    return store(sector * SECTOR_SIZE, buf, count * SECTOR_SIZE);
}

int ram0_hold(void)
{
    return disk.ops ? blockdev_get(&disk) : -ENXIO;
}

void ram0_release(void)
{
    blockdev_put(&disk);
}

int ram0_running(void)
{
    return running;
}

int ram0_load(uint32_t at, void *buf, size_t n)
{
    return at > BOARD_RAM0_SYSTEM || n > BOARD_RAM0_SYSTEM - at ? -EINVAL : load(DISK_BYTES + at, buf, n);
}

int ram0_store(uint32_t at, const void *buf, size_t n)
{
    return at > BOARD_RAM0_SYSTEM || n > BOARD_RAM0_SYSTEM - at ? -EINVAL : store(DISK_BYTES + at, buf, n);
}

static void give_up_pins(void)
{
    running = 0;
    settle();
    pio_sm_set_enabled(pio, sm, false);
    // the select line goes back to being held high by hand, which keeps the chip deaf to
    // whatever the other pins are used for next
    gpio_put(PIN_CS, 1);
    gpio_set_function(PIN_CS, GPIO_FUNC_SIO);
    for (unsigned i = 0; i < sizeof shared_pins; i++)
        gpio_deinit(shared_pins[i]);
    pins_release(shared_pins, sizeof shared_pins, OWNER);
}

static int ram0_start(struct blockdev *dev)
{
    pio_sm_config c = pio_get_default_sm_config();
    uint32_t out, id[2];
    int err = pins_claim(shared_pins, sizeof shared_pins, OWNER);

    (void)dev;
    if (err)
        return err;

    sm_config_set_wrap(&c, offset, offset + program.length - 1);
    sm_config_set_sideset(&c, 2, false, false);
    sm_config_set_sideset_pins(&c, PIN_CS);
    sm_config_set_out_pins(&c, PIN_SI, 1);
    sm_config_set_in_pins(&c, PIN_SO);
    sm_config_set_out_shift(&c, false, true, 32);
    sm_config_set_in_shift(&c, false, true, 32);
    sm_config_set_clkdiv(&c, (float)clock_get_hz(clk_sys) / (2.0f * CLOCK_HZ));
    pio_sm_set_pins_with_mask(pio, sm, 1u << PIN_CS, 1u << PIN_CS | 1u << PIN_SCK | 1u << PIN_SI);
    pio_sm_set_pindirs_with_mask(pio, sm, 1u << PIN_CS | 1u << PIN_SCK | 1u << PIN_SI,
                                 1u << PIN_CS | 1u << PIN_SCK | 1u << PIN_SI | 1u << PIN_SO);
    pio_gpio_init(pio, PIN_CS);
    pio_gpio_init(pio, PIN_SCK);
    pio_gpio_init(pio, PIN_SI);
    pio_gpio_init(pio, PIN_SO);
    pio_sm_init(pio, sm, offset, &c);
    pio_sm_set_enabled(pio, sm, true);
    running = 1;

    // the chip's maker and a byte that says it passed its tests, after an address that is not used
    out = CMD_ID << 24;
    err = transfer(&out, 32, id, 2);
    if (!err && (id[0] >> 16) != 0x0d5d)
        err = -ENODEV;
    if (err) {
        if (err == -ENODEV)
            kprintf("ram0: no PSRAM on the mainboard answers (%08x)\n", (unsigned)id[0]);
        give_up_pins();
    }
    return err;
}

static void ram0_stop(struct blockdev *dev)
{
    (void)dev;
    give_up_pins();
}

static const struct blockdev_ops ram0_ops = {
    .read = ram0_read,
    .write = ram0_write,
    .start = ram0_start,
    .stop = ram0_stop,
};

// Clocks one byte into the chip by hand, a number of bits at a time on as many of its data
// pins.
static void __not_in_flash_func(by_hand)(unsigned byte, unsigned width)
{
    const unsigned char data[] = { PIN_SI, PIN_SO, PIN_SIO2, PIN_SIO3 };

    for (unsigned i = 0; i < width; i++) {
        gpio_init(data[i]);
        gpio_set_dir(data[i], GPIO_OUT);
    }
    gpio_put(PIN_CS, 0);
    for (int shift = 8 - (int)width; shift >= 0; shift -= (int)width) {
        for (unsigned i = 0; i < width; i++)
            gpio_put(data[i], (byte >> (shift + (int)i)) & 1);
        // short enough that the whole byte is well inside the time the chip may stay selected
        busy_wait_at_least_cycles(HAND_CYCLES);
        gpio_put(PIN_SCK, 1);
        busy_wait_at_least_cycles(HAND_CYCLES);
        gpio_put(PIN_SCK, 0);
    }
    gpio_put(PIN_CS, 1);
    busy_wait_at_least_cycles(HAND_CYCLES);
    for (unsigned i = 0; i < width; i++)
        gpio_deinit(data[i]);
}

// A program that ran before a restart may have left the chip taking its commands four bits at
// a time, or with other settings of its own, and in the first state it would understand
// nothing this driver sends. What the chip holds is not touched.
static void to_first_state(void)
{
    gpio_init(PIN_SCK);
    gpio_set_dir(PIN_SCK, GPIO_OUT);
    by_hand(CMD_LEAVE_QUAD, 4);
    by_hand(CMD_RESET_ARM, 1);
    by_hand(CMD_RESET, 1);
    gpio_deinit(PIN_SCK);
    // the time the chip takes over a reset
    busy_wait_us_32(100);
}

int ram0_init(void)
{
    int claimed;

    gpio_init(PIN_CS);
    gpio_put(PIN_CS, 1);
    gpio_set_dir(PIN_CS, GPIO_OUT);
    // nothing else has the pins this early
    to_first_state();

    assemble();
    pio = pio0;
    claimed = pio_claim_unused_sm(pio, false);
    if (claimed < 0 || !pio_can_add_program(pio, &program))
        return -EBUSY;
    sm = (uint)claimed;
    offset = (uint)pio_add_program(pio, &program);

    disk.name = "ram0";
    disk.ops = &ram0_ops;
    disk.sectors = DISK_BYTES / SECTOR_SIZE;
    return blockdev_register(&disk);
}
