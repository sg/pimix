#include "drivers/audio.h"

#include <errno.h>
#include <string.h>

#include "core/arch.h"
#include "core/irq.h"
#include "core/pmem.h"
#include "core/sched.h"
#include "core/uaccess.h"
#include "fs/dev.h"
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/pwm.h"
#include "pimix/abi.h"

// The mainboard filters GP26 and GP27 into the left and right of its amplifier, so a pulse on
// each whose width follows the sample is the sound. Both pins are outputs of one PWM slice,
// whose two widths are one register: DMA writes that register once for every sample, at a
// rate one of its own timers sets, from two blocks of memory in turn. The interrupt at the
// end of a block fills it again while the other is being played.
//
// Silence is a pulse of half width, not none, since the samples go both ways from it. The
// first sound after the machine starts brings the pins up to that slowly, because a quick
// change is heard as a thump, and they are left there from then on.

#define PIN_LEFT   26
#define PIN_RIGHT  27
// The pulse repeats 73,000 times a second with the processor at 150 MHz, far above anything
// that can be heard, and has 2048 widths.
#define TOP        2047u
#define MIDDLE     1024u
#define BLOCK_MAX  512
#define FIFO_MAX   8192u

#define RATE_MIN   4000u
#define RATE_MAX   48000u

static struct {
    // samples that have been written and not yet played, as values for the PWM's register
    uint32_t *fifo;
    unsigned head, count, room;
    struct pimix_audio_format format;
    uint8_t open, running, rising, settling;
    // the widths last given for the two pins, and how far one sample moves them back towards
    // the middle once the last has been played
    uint16_t left, right, step;
    // the width during the first rise and how much one sample adds, both times 65536
    uint32_t rise, rise_step;
    // how many blocks in a row found nothing to play, and how many found both pins already
    // back at the middle
    unsigned idle_blocks, settled_blocks;
    unsigned block_frames;
    // the first bytes of a sample that a write ended in the middle of
    uint8_t part[4];
    unsigned part_bytes;
} au;

static uint32_t block[2][BLOCK_MAX];
static int channel[2], pacer;
static unsigned slice;
static struct waitq wait = WAITQ_INIT(wait);

static uint16_t towards(uint16_t level, unsigned target, unsigned step)
{
    if (level < target)
        return (uint16_t)(target - level > step ? level + step : target);
    return (uint16_t)(level - target > step ? level - step : target);
}

// Called from the interrupt.
static void fill(uint32_t *out, unsigned n)
{
    if (!au.count)
        au.idle_blocks++;
    if (au.settling && !au.count && au.left == MIDDLE && au.right == MIDDLE)
        au.settled_blocks++;
    for (unsigned i = 0; i < n; i++) {
        if (au.rising) {
            au.rise += au.rise_step;
            if (au.rise >= MIDDLE << 16) {
                au.rise = MIDDLE << 16;
                au.rising = 0;
            }
            au.left = au.right = (uint16_t)(au.rise >> 16);
        } else if (au.count) {
            uint32_t frame = au.fifo[au.head];

            au.head = (au.head + 1) % FIFO_MAX;
            au.count--;
            au.idle_blocks = 0;
            au.left = (uint16_t)frame;
            au.right = (uint16_t)(frame >> 16);
        } else if (au.settling) {
            au.left = towards(au.left, MIDDLE, au.step);
            au.right = towards(au.right, MIDDLE, au.step);
        }
        // with nothing to play and more expected, the pins stay where they are
        out[i] = au.left | (uint32_t)au.right << 16;
    }
}

static void interrupt(void *arg)
{
    (void)arg;
    for (unsigned i = 0; i < 2; i++) {
        if (!(dma_hw->ints1 & (1u << channel[i])))
            continue;
        dma_hw->ints1 = 1u << channel[i];
        // the other channel has started by itself, and starts this one again when it ends
        dma_channel_set_read_addr((uint)channel[i], block[i], false);
        fill(block[i], au.block_frames);
    }
    waitq_wake_all(&wait);
}

// The nearest the timer can come to a rate: the processor's clock times x over y.
static void set_rate(unsigned rate)
{
    uint32_t clock = clock_get_hz(clk_sys);
    unsigned best_x = 1, best_y = 0xffff;
    uint64_t best_error = UINT64_MAX;

    for (unsigned x = 1; x <= 16; x++) {
        uint64_t y = ((uint64_t)clock * x + rate / 2) / rate;

        if (y > 0xffff)
            break;

        uint64_t got = (uint64_t)clock * x * 1000 / y, want = (uint64_t)rate * 1000;
        uint64_t error = got > want ? got - want : want - got;

        if (error < best_error) {
            best_error = error;
            best_x = x;
            best_y = (unsigned)y;
        }
    }
    dma_timer_set_fraction((uint)pacer, (uint16_t)best_x, (uint16_t)best_y);
}

// A block lasts a fiftieth of a second, so that little is left to play when a program stops.
static unsigned block_frames(void)
{
    return au.format.rate / 50 > BLOCK_MAX ? BLOCK_MAX : au.format.rate / 50;
}

static void start(void)
{
    unsigned rate = au.format.rate;

    au.block_frames = block_frames();
    au.step = (uint16_t)(MIDDLE * 50 / rate + 1);
    // no more than a quarter of a second is ever waiting to be played
    au.room = rate / 4 > FIFO_MAX ? FIFO_MAX : rate / 4;
    // the first rise takes a fifth of a second
    au.rising = au.left != MIDDLE || au.right != MIDDLE;
    au.rise = (uint32_t)au.left << 16;
    au.rise_step = (MIDDLE << 16) / (rate / 5);
    au.idle_blocks = au.settled_blocks = 0;
    au.settling = 0;
    set_rate(rate);
    for (unsigned i = 0; i < 2; i++) {
        dma_channel_config c = dma_channel_get_default_config((uint)channel[i]);

        channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
        channel_config_set_read_increment(&c, true);
        channel_config_set_write_increment(&c, false);
        channel_config_set_dreq(&c, dma_get_timer_dreq((uint)pacer));
        channel_config_set_chain_to(&c, (uint)channel[!i]);
        fill(block[i], au.block_frames);
        dma_channel_configure((uint)channel[i], &c, &pwm_hw->slice[slice].cc, block[i], au.block_frames, false);
        dma_channel_set_irq1_enabled((uint)channel[i], true);
    }
    au.running = 1;
    dma_channel_start((uint)channel[0]);
}

static void stop(void)
{
    uint32_t state = irq_save();

    for (unsigned i = 0; i < 2; i++) {
        dma_channel_set_irq1_enabled((uint)channel[i], false);
        // neither may start the other while the two are being stopped
        hw_clear_bits(&dma_hw->ch[channel[i]].al1_ctrl, DMA_CH0_CTRL_TRIG_EN_BITS);
    }
    for (unsigned i = 0; i < 2; i++) {
        dma_channel_abort((uint)channel[i]);
        dma_hw->ints1 = 1u << channel[i];
    }
    pwm_hw->slice[slice].cc = au.left | (uint32_t)au.right << 16;
    au.running = 0;
    irq_restore(state);
}

// Waits until everything written has been played; -EINTR if a signal comes first.
static int drain(void)
{
    int err = 0;

    if (!au.running && au.count)
        start();

    uint32_t state = irq_save();

    // a block that found nothing new was filled while the last samples were being played, and
    // the one after it once they had been
    while (au.running && (au.count || au.idle_blocks < 2)) {
        err = waitq_sleep_signal(&wait, HZ);
        if (err == -EINTR)
            break;
        err = 0;
    }
    irq_restore(state);
    return err;
}

// Plays what is waiting, brings the pins back to the middle and stops.
static void finish(void)
{
    if (!au.running && au.count)
        start();
    if (!au.running)
        return;

    uint32_t state = irq_save();

    au.settling = 1;
    // the limit is for a fault that would otherwise leave the program unable to end
    for (unsigned late = 0; au.settled_blocks < 2 && late < 4;)
        if (waitq_sleep(&wait, HZ) == -ETIMEDOUT)
            late++;
    irq_restore(state);
    stop();
}

static int audio_open(struct file *f)
{
    (void)f;
    if (au.open)
        return -EBUSY;
    au.fifo = pmem_alloc(FIFO_MAX * sizeof *au.fifo);
    if (!au.fifo)
        return -ENOMEM;
    au.head = au.count = au.part_bytes = 0;
    au.format = (struct pimix_audio_format){ .rate = 8000, .bits = 8, .channels = 1 };
    au.room = FIFO_MAX;
    au.open = 1;
    return 0;
}

static void audio_close(struct file *f)
{
    (void)f;
    finish();
    pmem_free(au.fifo);
    au.fifo = NULL;
    au.open = 0;
}

static uint32_t frame_of(const uint8_t *p)
{
    unsigned level[2] = { 0, 0 };

    for (unsigned c = 0; c < au.format.channels; c++) {
        if (au.format.bits == 8) {
            level[c] = (unsigned)*p++ << 3;
        } else {
            level[c] = (uint16_t)((p[0] | p[1] << 8) + 0x8000) >> 5;
            p += 2;
        }
    }
    if (au.format.channels == 1)
        level[1] = level[0];
    return level[0] | (uint32_t)level[1] << 16;
}

static long audio_write(struct file *f, const void *buf, size_t n)
{
    const uint8_t *in = buf;
    unsigned frame_bytes = au.format.bits / 8 * au.format.channels;
    size_t done = 0;

    (void)f;
    while (done < n) {
        uint32_t state = irq_save();

        if (au.count >= au.room) {
            int err = waitq_sleep_signal(&wait, HZ);

            irq_restore(state);
            if (err == -EINTR)
                return done ? (long)done : -EINTR;
            continue;
        }
        irq_restore(state);

        uint32_t frame;

        if (au.part_bytes || n - done < frame_bytes) {
            au.part[au.part_bytes++] = in[done++];
            if (au.part_bytes < frame_bytes)
                continue;
            au.part_bytes = 0;
            frame = frame_of(au.part);
        } else {
            frame = frame_of(in + done);
            done += frame_bytes;
        }
        state = irq_save();
        au.fifo[(au.head + au.count++) % FIFO_MAX] = frame;
        irq_restore(state);
        // Playing begins once there is enough to fill the two blocks, or a sound's first
        // samples would be followed by a gap while the rest were still being written.
        if (!au.running && au.count >= 2 * block_frames())
            start();
    }
    return (long)n;
}

static int audio_ioctl(struct file *f, unsigned long request, void *arg)
{
    struct pimix_audio_format *format = arg;
    int err;

    (void)f;
    switch (request) {
    case PIMIX_AUDIO_DRAIN:
        return drain();
    case PIMIX_AUDIO_GETFMT:
        if (!user_writable(arg, sizeof *format))
            return -EFAULT;
        *format = au.format;
        return 0;
    case PIMIX_AUDIO_SETFMT:
        if (!user_readable(arg, sizeof *format))
            return -EFAULT;
        if (format->rate < RATE_MIN || format->rate > RATE_MAX || (format->bits != 8 && format->bits != 16) ||
            (format->channels != 1 && format->channels != 2))
            return -EINVAL;
        // what was written in the format before this one is played in it first
        err = drain();
        if (err)
            return err;
        finish();
        au.format = *format;
        au.part_bytes = 0;
        return 0;
    default:
        return -ENOTTY;
    }
}

static const struct file_ops audio_ops = {
    .open = audio_open,
    .close = audio_close,
    .write = audio_write,
    .ioctl = audio_ioctl,
};

int audio_init(void)
{
    int err;

    slice = pwm_gpio_to_slice_num(PIN_LEFT);
    pwm_set_wrap(slice, TOP);
    pwm_hw->slice[slice].cc = 0;
    pwm_set_enabled(slice, true);
    gpio_set_function(PIN_LEFT, GPIO_FUNC_PWM);
    gpio_set_function(PIN_RIGHT, GPIO_FUNC_PWM);

    channel[0] = dma_claim_unused_channel(true);
    channel[1] = dma_claim_unused_channel(true);
    pacer = dma_claim_unused_timer(true);
    err = irq_attach(DMA_IRQ_1, interrupt, NULL, "audio");
    if (err)
        return err;
    return dev_register("audio", &audio_ops, 0666, NULL);
}
