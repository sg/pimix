#include "fs/pipe.h"

#include <errno.h>
#include <string.h>

#include "board.h"
#include "core/arch.h"
#include "core/kmem.h"
#include "core/pmem.h"
#include "core/sched.h"
#include "fs/poll.h"

#define PIPE_SIZE BOARD_PIPE

// A board with little memory for programs has pipes smaller than the pages that is given in.
static uint8_t *buffer_alloc(void)
{
    return PIPE_SIZE < PMEM_PAGE_SIZE ? kmalloc(PIPE_SIZE) : pmem_alloc(PIPE_SIZE);
}

static void buffer_free(uint8_t *buf)
{
    if (PIPE_SIZE < PMEM_PAGE_SIZE)
        kfree(buf);
    else
        pmem_free(buf);
}

struct pipe {
    uint8_t *buf;
    uint32_t head;
    uint32_t used;
    uint32_t readers;
    uint32_t writers;
    struct waitq read_wait;
    struct waitq write_wait;
};

static const struct file_ops read_ops, write_ops;

// Sleeps until the other end does something; returns -EINTR if a signal for the caller came
// first. The kernel is not preempted by other tasks, so nothing can change between the
// caller's test and the sleep.
static int wait_on(struct waitq *q)
{
    uint32_t state = irq_save();
    int woken = waitq_sleep_signal(q, 0);

    irq_restore(state);
    return woken;
}

static long pipe_read(struct file *f, void *buf, size_t n)
{
    struct pipe *p = f->data;
    uint8_t *out = buf;

    if (!n)
        return 0;
    while (!p->used) {
        // with nobody left to write, the end of what was written is the end of the file
        if (!p->writers)
            return 0;
        if (f->flags & PIMIX_O_NONBLOCK)
            return -EAGAIN;
        if (wait_on(&p->read_wait) == -EINTR)
            return -EINTR;
    }

    size_t got = n < p->used ? n : p->used;
    size_t first = PIPE_SIZE - p->head < got ? PIPE_SIZE - p->head : got;

    memcpy(out, p->buf + p->head, first);
    memcpy(out + first, p->buf, got - first);
    p->head = (p->head + (uint32_t)got) % PIPE_SIZE;
    p->used -= (uint32_t)got;
    waitq_wake_all(&p->write_wait);
    poll_notify();
    return (long)got;
}

static long pipe_write(struct file *f, const void *buf, size_t n)
{
    struct pipe *p = f->data;
    const uint8_t *in = buf;
    size_t done = 0;

    while (done < n) {
        // a small write waits for room for all of it, so that it arrives in one piece
        size_t need = n <= PIPE_ATOMIC ? n : 1;

        if (!p->readers)
            return done ? (long)done : -EPIPE;
        if (PIPE_SIZE - p->used < need) {
            if (f->flags & PIMIX_O_NONBLOCK)
                return done ? (long)done : -EAGAIN;
            if (wait_on(&p->write_wait) == -EINTR)
                return done ? (long)done : -EINTR;
            continue;
        }

        size_t room = PIPE_SIZE - p->used, chunk = n - done < room ? n - done : room;
        uint32_t tail = (p->head + p->used) % PIPE_SIZE;
        size_t first = PIPE_SIZE - tail < chunk ? PIPE_SIZE - tail : chunk;

        memcpy(p->buf + tail, in + done, first);
        memcpy(p->buf, in + done + first, chunk - first);
        p->used += (uint32_t)chunk;
        done += chunk;
        waitq_wake_all(&p->read_wait);
        poll_notify();
    }
    return (long)done;
}

static void pipe_close(struct file *f)
{
    struct pipe *p = f->data;

    if (f->ops == &read_ops)
        p->readers--;
    else
        p->writers--;
    // whoever waits at the other end has to learn that nothing more will come
    waitq_wake_all(&p->read_wait);
    waitq_wake_all(&p->write_wait);
    poll_notify();
    if (!p->readers && !p->writers) {
        buffer_free(p->buf);
        kfree(p);
    }
}

static unsigned read_poll(struct file *f)
{
    struct pipe *p = f->data;

    return (p->used ? PIMIX_POLLIN : 0) | (p->writers ? 0 : PIMIX_POLLHUP);
}

static unsigned write_poll(struct file *f)
{
    struct pipe *p = f->data;

    return (p->used < PIPE_SIZE ? PIMIX_POLLOUT : 0) | (p->readers ? 0 : PIMIX_POLLERR);
}

static const struct file_ops read_ops = { .read = pipe_read, .close = pipe_close, .poll = read_poll };
static const struct file_ops write_ops = { .write = pipe_write, .close = pipe_close, .poll = write_poll };

int pipe_create(struct file *ends[2])
{
    struct pipe *p = kzalloc(sizeof *p);

    ends[0] = file_alloc(&read_ops, NULL, PIMIX_O_RDONLY);
    ends[1] = file_alloc(&write_ops, NULL, PIMIX_O_WRONLY);
    if (p)
        p->buf = buffer_alloc();
    if (!p || !p->buf || !ends[0] || !ends[1]) {
        if (p)
            buffer_free(p->buf);
        kfree(p);
        kfree(ends[0]);
        kfree(ends[1]);
        return -ENOMEM;
    }
    list_init(&p->read_wait.tasks);
    list_init(&p->write_wait.tasks);
    p->readers = p->writers = 1;
    ends[0]->data = ends[1]->data = p;
    return 0;
}
