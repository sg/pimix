#include "fs/logdev.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "core/arch.h"
#include "core/cred.h"
#include "core/sched.h"
#include "fs/dev.h"
#include "fs/poll.h"

#define QUEUE_SIZE 1024
// room for the writer's number in front of what it wrote
#define PREFIX_MAX 12

// Each message in the queue has its length in front of it, in two bytes.
static uint8_t queue[QUEUE_SIZE];
static uint32_t head, used;
static unsigned lost;
static int has_reader;
static struct waitq readers = WAITQ_INIT(readers);

static void put(const void *from, size_t n)
{
    for (size_t i = 0; i < n; i++)
        queue[(head + used++) % QUEUE_SIZE] = ((const uint8_t *)from)[i];
}

static void take(void *to, size_t n)
{
    for (size_t i = 0; i < n; i++, used--) {
        ((uint8_t *)to)[i] = queue[head];
        head = (head + 1) % QUEUE_SIZE;
    }
}

static int log_open(struct file *f)
{
    if ((f->flags & PIMIX_O_ACCMODE) == PIMIX_O_WRONLY)
        return 0;
    // two readers would each get some of the messages
    if (has_reader)
        return -EBUSY;
    has_reader = 1;
    return 0;
}

static void log_close(struct file *f)
{
    if ((f->flags & PIMIX_O_ACCMODE) != PIMIX_O_WRONLY)
        has_reader = 0;
}

static long log_read(struct file *f, void *buf, size_t n)
{
    char note[48];
    uint16_t len;

    while (!used && !lost) {
        if (f->flags & PIMIX_O_NONBLOCK)
            return -EAGAIN;

        uint32_t state = irq_save();
        int woken = waitq_sleep_signal(&readers, 0);

        irq_restore(state);
        if (woken == -EINTR)
            return -EINTR;
    }
    if (!used) {
        // <44> is a warning from the logging itself
        len = (uint16_t)snprintf(note, sizeof note, "0 <44>%u messages were lost", lost);
        lost = 0;
        n = n < len ? n : len;
        memcpy(buf, note, n);
        return (long)n;
    }
    take(&len, sizeof len);
    n = n < len ? n : len;
    take(buf, n);
    head = (head + len - n) % QUEUE_SIZE;
    used -= len - n;
    return (long)n;
}

static long log_write(struct file *f, const void *buf, size_t n)
{
    char prefix[PREFIX_MAX];
    size_t text = n < LOG_LINE_MAX - PREFIX_MAX ? n : LOG_LINE_MAX - PREFIX_MAX;
    int before = snprintf(prefix, sizeof prefix, "%u ", (unsigned)cred_current()->euid);
    uint16_t len = (uint16_t)((size_t)before + text);

    (void)f;
    // A writer never waits, or a system whose log is not being read would let nobody log in.
    if (QUEUE_SIZE - used < sizeof len + len) {
        lost++;
    } else {
        put(&len, sizeof len);
        put(prefix, (size_t)before);
        put(buf, text);
    }
    waitq_wake_all(&readers);
    poll_notify();
    return (long)n;
}

static unsigned log_poll(struct file *f)
{
    (void)f;
    return (used || lost ? PIMIX_POLLIN : 0) | PIMIX_POLLOUT;
}

static const struct file_ops log_ops = {
    .open = log_open, .read = log_read, .write = log_write, .close = log_close, .poll = log_poll
};

int logdev_init(void)
{
    return dev_register("log", &log_ops, 0622, NULL);
}
