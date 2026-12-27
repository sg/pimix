#include "drivers/sd.h"

#include <errno.h>
#include <string.h>

#include "block/block.h"
#include "core/arch.h"
#include "core/irq.h"
#include "core/kprintf.h"
#include "core/ktime.h"
#include "core/lock.h"
#include "core/sched.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "hardware/timer.h"

// The SD card in the PicoCalc's slot, spoken to in the card's SPI mode on SPI0.

#define PIN_MISO   16
#define PIN_CS     17
#define PIN_SCK    18
#define PIN_MOSI   19
// low while a card is in the slot
#define PIN_DETECT 22

// A card must be started at no more than 400 kHz, and in SPI mode takes no more than 25 MHz.
#define SLOW_HZ 400000u
#define FAST_HZ 25000000u

#define CMD_GO_IDLE        0
#define CMD_SEND_IF_COND   8
#define CMD_SEND_CSD       9
#define CMD_STOP           12
#define CMD_SEND_STATUS    13
#define CMD_SET_BLOCKLEN   16
#define CMD_READ_ONE       17
#define CMD_READ_MANY      18
#define CMD_WRITE_ONE      24
#define CMD_WRITE_MANY     25
#define CMD_APP            55
#define CMD_READ_OCR       58
#define CMD_CRC_ON_OFF     59
#define ACMD_SET_PRE_ERASE 23
#define ACMD_SEND_OP_COND  41

#define R1_IDLE    0x01
#define R1_ILLEGAL 0x04
#define R1_CRC     0x08
#define NO_ANSWER  0xff

#define TOKEN_BLOCK      0xfe
#define TOKEN_MANY_BLOCK 0xfc
#define TOKEN_MANY_STOP  0xfd

#define READ_TIMEOUT_MS  300
// The standard allows half a second, but in a long run of writes some cards take more than one, and
// what cannot be written is lost.
#define WRITE_TIMEOUT_MS 5000
#define START_TIMEOUT_MS 2000
// how long the card is asked again and again without another task being let in between
#define SPIN_US          300
#define ATTEMPTS         3

static struct blockdev partitions[BLOCK_PARTS_MAX] = {
    { .name = "sd0p1" }, { .name = "sd0p2" }, { .name = "sd0p3" }, { .name = "sd0p4" },
};
static struct blockdev card = { .name = "sd0", .parts = partitions };

// held for the whole of each exchange with the card
static struct mutex lock = MUTEX_INIT(lock);
static struct waitq dma_wait = WAITQ_INIT(dma_wait);
static volatile uint8_t dma_busy;
static int dma_tx, dma_rx;
// what DMA sends while it only receives, and where what it receives goes while it only
// sends; both in SRAM, where reading and writing them does not wait on the flash
static uint8_t ones = 0xff, sink;
// Blocks are received here because the pool can be PSRAM, where a write can wait on the flash long
// enough for the SPI's eight-byte receive FIFO to overflow, and sent from here because another task
// may change a block in the cache after its CRC was worked out.
static uint8_t bounce[SECTOR_SIZE];
// a card of more than 2 GB numbers its blocks; a smaller one of the first kind counts bytes
static uint8_t block_addressed;
static uint8_t crc_on;
static uint8_t attached;
// the card was not started again after an error, so how it is addressed is not known
static uint8_t stale;

static uint32_t start_card(const char **why, const char **kind);

static uint8_t exchange(uint8_t out)
{
    spi_hw_t *hw = spi_get_hw(spi0);

    hw->dr = out;
    while (!(hw->sr & SPI_SSPSR_RNE_BITS))
        ;
    return (uint8_t)hw->dr;
}

static void dma_interrupt(void *arg)
{
    (void)arg;
    if (dma_hw->ints0 & (1u << dma_rx)) {
        dma_hw->ints0 = 1u << dma_rx;
        dma_busy = 0;
        waitq_wake_all(&dma_wait);
    }
}

// Clocks n bytes out and in by DMA, while this task sleeps: out from `out` or all ones, in to
// `in` or nowhere.
static int exchange_block(const uint8_t *out, uint8_t *in, size_t n)
{
    spi_hw_t *hw = spi_get_hw(spi0);
    dma_channel_config c = dma_channel_get_default_config((uint)dma_tx);
    int result = 0;

    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_dreq(&c, spi_get_dreq(spi0, true));
    channel_config_set_read_increment(&c, out != NULL);
    channel_config_set_write_increment(&c, false);
    dma_channel_configure((uint)dma_tx, &c, &spi_get_hw(spi0)->dr, out ? out : &ones, n, false);

    c = dma_channel_get_default_config((uint)dma_rx);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_dreq(&c, spi_get_dreq(spi0, false));
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, in != NULL);
    // the receive FIFO fills while this channel waits, and the transmit FIFO only empties
    channel_config_set_high_priority(&c, true);
    dma_channel_configure((uint)dma_rx, &c, in ? in : &sink, &spi_get_hw(spi0)->dr, n, false);

    hw->icr = SPI_SSPICR_RORIC_BITS;
    dma_busy = 1;
    dma_start_channel_mask(1u << dma_tx | 1u << dma_rx);
    uint32_t state = irq_save();
    // a block takes 0.2 ms at 25 MHz, so this is long only for a byte lost to an overflow
    while (dma_busy && !result) {
        if (waitq_sleep(&dma_wait, HZ / 10) == -ETIMEDOUT && dma_busy)
            result = -EIO;
    }
    irq_restore(state);
    if (result) {
        dma_channel_abort((uint)dma_tx);
        dma_channel_abort((uint)dma_rx);
        dma_busy = 0;
        while (hw->sr & SPI_SSPSR_BSY_BITS)
            ;
        // left in the FIFO, these would be taken as the card's answer to what is sent next
        while (hw->sr & SPI_SSPSR_RNE_BITS)
            (void)hw->dr;
    }
    if (hw->ris & SPI_SSPRIS_RORRIS_BITS) {
        hw->icr = SPI_SSPICR_RORIC_BITS;
        result = -EOVERFLOW;
    }
    return result;
}

static uint8_t crc7(const uint8_t *p, size_t n)
{
    uint8_t crc = 0;

    while (n--) {
        uint8_t byte = *p++;

        for (int bit = 0; bit < 8; bit++, byte <<= 1) {
            crc <<= 1;
            if ((byte ^ crc) & 0x80)
                crc ^= 0x09;
        }
    }
    return crc & 0x7f;
}

// what each value of a byte does to the CRC; in SRAM, as it is read for every byte to and from the card
static uint16_t crc16_table[256];

static void crc16_init(void)
{
    for (unsigned i = 0; i < 256; i++) {
        unsigned crc = i << 8;

        for (int bit = 0; bit < 8; bit++)
            crc = crc << 1 ^ (crc & 0x8000 ? 0x1021 : 0);
        crc16_table[i] = (uint16_t)crc;
    }
}

// The CRC that follows every block of data: polynomial 0x1021, starting from 0.
static uint16_t crc16(const uint8_t *p, size_t n)
{
    uint32_t crc = 0;

    while (n--)
        crc = (crc << 8 & 0xffff) ^ crc16_table[crc >> 8 ^ *p++];
    return (uint16_t)crc;
}

// Clocks the card until it sends something other than `not`, which is what it sends while it
// is busy (0) or has nothing yet to say (0xff); gives that, or `not` when the time is up.
static uint8_t wait_while(uint8_t not, unsigned ms)
{
    uint64_t start = ktime_monotonic_us();

    for (;;) {
        uint8_t got = exchange(0xff);
        uint64_t waited = ktime_monotonic_us() - start;

        if (got != not)
            return got;
        if (waited > (uint64_t)ms * 1000)
            return not;
        // a card can be busy for a good part of a second, which other tasks can use
        if (waited > SPIN_US)
            sched_yield();
    }
}

static int wait_ready(unsigned ms)
{
    uint64_t start = ktime_monotonic_us();

    for (;;) {
        uint64_t waited = ktime_monotonic_us() - start;

        if (exchange(0xff) == 0xff)
            return 1;
        if (waited > (uint64_t)ms * 1000)
            return 0;
        if (waited > SPIN_US)
            sched_yield();
    }
}

static void deselect(void)
{
    gpio_put(PIN_CS, 1);
    // the card lets go of its output only after another eight clocks
    exchange(0xff);
}

// Sends a command and gives the first byte of the card's answer, leaving the card selected for
// what follows.
static uint8_t command(uint8_t index, uint32_t arg)
{
    uint8_t frame[6] = { (uint8_t)(0x40 | index), (uint8_t)(arg >> 24), (uint8_t)(arg >> 16),
                         (uint8_t)(arg >> 8), (uint8_t)arg, 0 };
    uint8_t answer = NO_ANSWER;

    frame[5] = (uint8_t)(crc7(frame, 5) << 1 | 1);
    // a stop is sent into the data the card is sending, and every other command starts afresh
    if (index != CMD_STOP) {
        deselect();
        gpio_put(PIN_CS, 0);
        exchange(0xff);
        if (index != CMD_GO_IDLE && !wait_ready(WRITE_TIMEOUT_MS))
            return NO_ANSWER;
    }
    for (unsigned i = 0; i < sizeof frame; i++)
        exchange(frame[i]);
    // the byte after a stop is the end of the data, not an answer
    if (index == CMD_STOP)
        exchange(0xff);
    for (int tries = 0; tries < 10 && (answer & 0x80); tries++)
        answer = exchange(0xff);
    return answer;
}

static uint8_t app_command(uint8_t index, uint32_t arg)
{
    uint8_t answer = command(CMD_APP, 0);

    return answer > R1_IDLE ? answer : command(index, arg);
}

// Takes n bytes of data, and the CRC after them, that the card sends after a token.
static int receive(uint8_t *buf, size_t n)
{
    uint8_t *in = n < 64 ? buf : bounce;
    uint16_t crc;
    int err;

    if (wait_while(0xff, READ_TIMEOUT_MS) != TOKEN_BLOCK)
        return -EIO;
    if (in == buf) {
        for (size_t i = 0; i < n; i++)
            buf[i] = exchange(0xff);
    } else {
        err = exchange_block(NULL, bounce, n);
        if (err)
            return err;
    }
    crc = (uint16_t)(exchange(0xff) << 8);
    crc |= exchange(0xff);
    if (crc_on && crc != crc16(in, n))
        return -EILSEQ;
    if (in != buf)
        memcpy(buf, bounce, n);
    return 0;
}

static int read_sectors(uint32_t sector, uint32_t count, uint8_t *buf)
{
    uint8_t answer = command(count > 1 ? CMD_READ_MANY : CMD_READ_ONE, block_addressed ? sector : sector * SECTOR_SIZE);
    int err = answer ? -EIO : 0;

    for (uint32_t i = 0; !err && i < count; i++)
        err = receive(buf + i * SECTOR_SIZE, SECTOR_SIZE);
    if (count > 1) {
        // sent even after a garbled answer, as the card may be sending anyway, and again while
        // it says the stop arrived garbled, since a card left sending misreads every command
        for (int tries = 0; tries < ATTEMPTS && (command(CMD_STOP, 0) & (0x80 | R1_CRC)); tries++)
            ;
        if (!wait_ready(READ_TIMEOUT_MS) && !err)
            err = -EIO;
    }
    deselect();
    return err;
}

static int write_sectors(uint32_t sector, const struct block_part *parts, unsigned n)
{
    const uint8_t *from = parts->data;
    uint32_t count = 0, left = parts->count;
    uint8_t answer;
    int err = 0;

    for (unsigned i = 0; i < n; i++)
        count += parts[i].count;
    // told how many blocks are coming, a card can erase them all at once
    if (count > 1)
        app_command(ACMD_SET_PRE_ERASE, count);
    answer = command(count > 1 ? CMD_WRITE_MANY : CMD_WRITE_ONE, block_addressed ? sector : sector * SECTOR_SIZE);
    if (answer)
        err = -EIO;
    for (uint32_t i = 0; !err && i < count; i++) {
        uint16_t crc;

        if (!left) {
            parts++;
            from = parts->data;
            left = parts->count;
        }
        memcpy(bounce, from, SECTOR_SIZE);
        from += SECTOR_SIZE;
        left--;
        crc = crc_on ? crc16(bounce, SECTOR_SIZE) : 0xffff;
        exchange(0xff);
        exchange(count > 1 ? TOKEN_MANY_BLOCK : TOKEN_BLOCK);
        err = exchange_block(bounce, NULL, SECTOR_SIZE);
        if (err)
            break;
        exchange((uint8_t)(crc >> 8));
        exchange((uint8_t)crc);
        // the card says at once whether it took the block, and is then busy writing it
        if ((exchange(0xff) & 0x1f) != 0x05)
            err = -EIO;
        else if (!wait_ready(WRITE_TIMEOUT_MS))
            err = -EIO;
    }
    // sent even after a garbled answer or a refused block, as the card may be waiting for data
    if (count > 1) {
        if (wait_ready(WRITE_TIMEOUT_MS)) {
            exchange(TOKEN_MANY_STOP);
            exchange(0xff);
        }
        if (!wait_ready(WRITE_TIMEOUT_MS))
            err = -EIO;
    }
    // a block the card took can still have failed to be written, which only its status tells
    if (!err && (command(CMD_SEND_STATUS, 0) || exchange(0xff)))
        err = -EIO;
    deselect();
    return err;
}

// Starts the card afresh before another attempt, since one left mid-transfer by an error can
// misread what comes next; a card of another size has been swapped and is not written to.
static int restart(void)
{
    const char *why, *kind;

    // a card that is still busy does not hear that it is to start
    deselect();
    gpio_put(PIN_CS, 0);
    // One that was left in the middle of writing several blocks takes everything but this for the
    // next block, and any other card takes it for nothing.
    if (wait_ready(WRITE_TIMEOUT_MS)) {
        exchange(TOKEN_MANY_STOP);
        exchange(0xff);
        wait_ready(WRITE_TIMEOUT_MS);
    }
    stale = start_card(&why, &kind) != card.sectors;
    deselect();
    return !stale;
}

static const char *why_failed(int err)
{
    return err == -EILSEQ ? "bad CRC" : err == -EOVERFLOW ? "SPI receive overflow" : "error";
}

static int sd_read(struct blockdev *dev, uint32_t sector, uint32_t count, void *buf)
{
    int err = -ENXIO;

    (void)dev;
    mutex_lock(&lock);
    for (int tries = 0; attached && err && tries < ATTEMPTS; tries++) {
        if ((tries || stale) && !restart()) {
            err = -EIO;
            continue;
        }
        err = read_sectors(sector, count, buf);
    }
    mutex_unlock(&lock);
    if (err && err != -ENXIO) {
        static uint32_t shown;

        kprintf_failure(&shown, "sd0: %s reading %u sectors from %u\n", why_failed(err), (unsigned)count, (unsigned)sector);
        err = -EIO;
    }
    return err;
}

static int sd_write_parts(struct blockdev *dev, uint32_t sector, const struct block_part *parts, unsigned n)
{
    int err = -ENXIO;

    (void)dev;
    mutex_lock(&lock);
    for (int tries = 0; attached && err && tries < ATTEMPTS; tries++) {
        if ((tries || stale) && !restart()) {
            err = -EIO;
            continue;
        }
        err = write_sectors(sector, parts, n);
    }
    mutex_unlock(&lock);
    if (err && err != -ENXIO) {
        static uint32_t shown;

        kprintf_failure(&shown, "sd0: %s writing sectors from %u\n", why_failed(err), (unsigned)sector);
        err = -EIO;
    }
    return err;
}

static int sd_write(struct blockdev *dev, uint32_t sector, uint32_t count, const void *buf)
{
    struct block_part all = { buf, count };

    return sd_write_parts(dev, sector, &all, 1);
}

static const struct blockdev_ops sd_ops = { .read = sd_read, .write = sd_write, .write_parts = sd_write_parts };

static uint32_t bits(const uint8_t *csd, unsigned high, unsigned low)
{
    uint32_t value = 0;

    // the 128 bits are numbered from the last bit of the last byte
    for (unsigned bit = high + 1; bit-- > low;)
        value = value << 1 | ((csd[15 - bit / 8] >> (bit % 8)) & 1);
    return value;
}

// Brings a card that has just been put in, or just powered, to where it reads and writes;
// gives its size in sectors, or 0 with the reason in *why.
static uint32_t start_card(const char **why, const char **kind)
{
    uint8_t answer = NO_ANSWER, extra[4], csd[16];
    uint32_t sectors;
    uint64_t start;
    int v2;

    spi_set_baudrate(spi0, SLOW_HZ);
    block_addressed = 0;
    gpio_put(PIN_CS, 1);
    // a card wakes in its own mode and changes to SPI on the first command, after being
    // given at least 74 clocks to get ready
    for (int i = 0; i < 10; i++)
        exchange(0xff);
    for (int tries = 0; tries < 10 && answer != R1_IDLE; tries++)
        answer = command(CMD_GO_IDLE, 0);
    *why = "does not answer";
    if (answer != R1_IDLE)
        return 0;

    // every block is then checked on its way in and on its way out
    crc_on = command(CMD_CRC_ON_OFF, 1) == R1_IDLE;

    answer = command(CMD_SEND_IF_COND, 0x1aa);
    v2 = answer == R1_IDLE;
    if (v2) {
        for (int i = 0; i < 4; i++)
            extra[i] = exchange(0xff);
        *why = "does not work at 3.3 V";
        if ((extra[2] & 0x0f) != 0x01 || extra[3] != 0xaa)
            return 0;
    } else if (!(answer & R1_ILLEGAL)) {
        return 0;
    }

    // the card is asked whether it has finished starting until it says so
    start = ktime_monotonic_us();
    do {
        answer = app_command(ACMD_SEND_OP_COND, v2 ? 0x40000000u : 0);
        if (answer == R1_IDLE)
            ksleep_ms(10);
    } while (answer == R1_IDLE && ktime_monotonic_us() - start < START_TIMEOUT_MS * 1000u);
    *why = answer == R1_IDLE ? "did not finish starting" : "is not an SD card";
    if (answer != 0)
        return 0;

    if (v2) {
        *why = "gave no operating conditions";
        if (command(CMD_READ_OCR, 0) != 0)
            return 0;
        for (int i = 0; i < 4; i++)
            extra[i] = exchange(0xff);
        block_addressed = (extra[0] & 0x40) != 0;
    }
    *why = "refused a block size of 512";
    if (!block_addressed && command(CMD_SET_BLOCKLEN, SECTOR_SIZE) != 0)
        return 0;

    *why = "gave no size";
    if (command(CMD_SEND_CSD, 0) != 0 || receive(csd, sizeof csd) != 0)
        return 0;
    if (bits(csd, 127, 126) == 0) {
        // the first layout: a count of blocks, a power of two to multiply it by, and a block
        // size that is itself a power of two
        uint32_t c_size = bits(csd, 73, 62), mult = bits(csd, 49, 47), block_len = bits(csd, 83, 80);

        sectors = (c_size + 1) << (mult + 2 + block_len - 9);
        *kind = "SD";
    } else {
        sectors = (bits(csd, 69, 48) + 1) * 1024;
        *kind = sectors > 64u * 1024 * 2048 ? "SDXC" : "SDHC";
    }
    deselect();
    spi_set_baudrate(spi0, FAST_HZ);
    return sectors;
}

static void attach(void)
{
    const char *why = "", *kind = "";
    uint32_t sectors;

    mutex_lock(&lock);
    sectors = start_card(&why, &kind);
    if (!sectors)
        deselect();
    attached = sectors != 0;
    stale = 0;
    mutex_unlock(&lock);
    if (!sectors) {
        kprintf_alert("sd0: the card %s\n", why);
        return;
    }
    kprintf("sd0: %s card, %u MB\n", kind, (unsigned)(sectors / 2048));
    blockdev_changed(&card, sectors);
}

static void detach(void)
{
    mutex_lock(&lock);
    attached = 0;
    mutex_unlock(&lock);
    if (card.sectors) {
        kprintf("sd0: card removed\n");
        blockdev_changed(&card, 0);
    }
}

// Looks four times a second for a card going in or coming out.
static void watcher(void *arg)
{
    int present = card.sectors != 0, seen = present;

    (void)arg;
    preempt_disable();
    for (;;) {
        int now;

        ksleep_ms(250);
        now = !gpio_get(PIN_DETECT);
        // acted on when two looks agree, since the switch in the slot bounces
        if (now == seen && now != present) {
            present = now;
            if (present)
                attach();
            else
                detach();
        }
        seen = now;
    }
}

int sd_init(void)
{
    int err;

    spi_init(spi0, SLOW_HZ);
    gpio_set_function(PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(PIN_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(PIN_MISO, GPIO_FUNC_SPI);
    gpio_pull_up(PIN_MISO);
    gpio_init(PIN_CS);
    gpio_put(PIN_CS, 1);
    gpio_set_dir(PIN_CS, GPIO_OUT);
    gpio_init(PIN_DETECT);
    gpio_pull_up(PIN_DETECT);
    // time for the pull-up to raise the line of an empty slot
    busy_wait_us(100);

    crc16_init();
    dma_tx = dma_claim_unused_channel(true);
    dma_rx = dma_claim_unused_channel(true);
    err = irq_attach(DMA_IRQ_0, dma_interrupt, NULL, "dma");
    if (err)
        return err;
    dma_channel_set_irq0_enabled((uint)dma_rx, true);

    card.ops = &sd_ops;
    err = blockdev_register(&card);
    if (err)
        return err;
    // a card that is in at power-on is ready before the first program runs
    if (!gpio_get(PIN_DETECT))
        attach();
    if (!kthread_create("sd", watcher, NULL, PRIO_KERNEL, KSTACK_SIZE))
        return -ENOMEM;
    return 0;
}
