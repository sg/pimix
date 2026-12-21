#include <errno.h>
#include "core/arch.h"
#include "core/kmem.h"
#include "core/ktime.h"
#include "core/sched.h"
#include "lwip/err.h"
#include "lwip/sys.h"
#include "net/net.h"

// The one lock for lwIP and the radio's driver, which the task that holds it may take again.
static struct mutex lock = MUTEX_INIT(lock);
static struct task *holder;
static unsigned depth;

void net_lock(void)
{
    if (holder == current_task) {
        depth++;
        return;
    }
    mutex_lock(&lock);
    holder = current_task;
    depth = 1;
}

void net_unlock(void)
{
    if (--depth == 0) {
        holder = NULL;
        mutex_unlock(&lock);
    }
}

int net_locked(void)
{
    return holder == current_task;
}

void sys_init(void)
{
}

u32_t sys_now(void)
{
    return (u32_t)(ktime_monotonic_us() / 1000);
}

u32_t sys_jiffies(void)
{
    return sched_ticks();
}

sys_prot_t sys_arch_protect(void)
{
    return irq_save();
}

void sys_arch_unprotect(sys_prot_t state)
{
    irq_restore(state);
}

// Sleeps on q until woken or until the tick `end`; with no time limit it sleeps until woken.
// Returns -ETIMEDOUT once the time has passed. Interrupts are off, as waitq_sleep() needs.
static int sleep_until(struct waitq *q, int limited, uint32_t end)
{
    if (!limited)
        return waitq_sleep(q, 0);

    int32_t left = (int32_t)(end - sched_ticks());

    if (left <= 0)
        return -ETIMEDOUT;
    waitq_sleep(q, (uint32_t)left);
    return 0;
}

err_t sys_sem_new(sys_sem_t *s, u8_t count)
{
    list_init(&s->wait.tasks);
    s->count = count;
    s->valid = 1;
    return ERR_OK;
}

void sys_sem_free(sys_sem_t *s)
{
    s->valid = 0;
}

void sys_sem_signal(sys_sem_t *s)
{
    uint32_t state = irq_save();

    s->count++;
    waitq_wake_one(&s->wait);
    irq_restore(state);
}

u32_t sys_arch_sem_wait(sys_sem_t *s, u32_t timeout)
{
    uint32_t end = sched_ticks() + MS_TO_TICKS(timeout);
    uint32_t state = irq_save();

    while (!s->count) {
        if (sleep_until(&s->wait, timeout != 0, end) == -ETIMEDOUT) {
            irq_restore(state);
            return SYS_ARCH_TIMEOUT;
        }
    }
    s->count--;
    irq_restore(state);
    return 0;
}

err_t sys_mutex_new(sys_mutex_t *m)
{
    m->lock = (struct mutex)MUTEX_INIT(m->lock);
    m->valid = 1;
    return ERR_OK;
}

void sys_mutex_free(sys_mutex_t *m)
{
    m->valid = 0;
}

void sys_mutex_lock(sys_mutex_t *m)
{
    mutex_lock(&m->lock);
}

void sys_mutex_unlock(sys_mutex_t *m)
{
    mutex_unlock(&m->lock);
}

err_t sys_mbox_new(sys_mbox_t *m, int size)
{
    m->slot = kmalloc((size_t)size * sizeof *m->slot);
    if (!m->slot)
        return ERR_MEM;
    list_init(&m->readers.tasks);
    list_init(&m->writers.tasks);
    m->size = (uint16_t)size;
    m->head = m->used = 0;
    return ERR_OK;
}

void sys_mbox_free(sys_mbox_t *m)
{
    kfree(m->slot);
    m->slot = NULL;
}

// Interrupts are off.
static void put(sys_mbox_t *m, void *msg)
{
    m->slot[(m->head + m->used) % m->size] = msg;
    m->used++;
    waitq_wake_one(&m->readers);
}

void sys_mbox_post(sys_mbox_t *m, void *msg)
{
    uint32_t state = irq_save();

    while (m->used == m->size)
        waitq_sleep(&m->writers, 0);
    put(m, msg);
    irq_restore(state);
}

err_t sys_mbox_trypost(sys_mbox_t *m, void *msg)
{
    uint32_t state = irq_save();
    err_t err = ERR_MEM;

    if (m->used < m->size) {
        put(m, msg);
        err = ERR_OK;
    }
    irq_restore(state);
    return err;
}

err_t sys_mbox_trypost_fromisr(sys_mbox_t *m, void *msg)
{
    return sys_mbox_trypost(m, msg);
}

// Interrupts are off.
static void *take(sys_mbox_t *m)
{
    void *msg = m->slot[m->head];

    m->head = (uint16_t)((m->head + 1) % m->size);
    m->used--;
    waitq_wake_one(&m->writers);
    return msg;
}

u32_t sys_arch_mbox_fetch(sys_mbox_t *m, void **msg, u32_t timeout)
{
    uint32_t end = sched_ticks() + MS_TO_TICKS(timeout);
    uint32_t state = irq_save();

    while (!m->used) {
        if (sleep_until(&m->readers, timeout != 0, end) == -ETIMEDOUT) {
            irq_restore(state);
            if (msg)
                *msg = NULL;
            return SYS_ARCH_TIMEOUT;
        }
    }

    void *got = take(m);

    irq_restore(state);
    if (msg)
        *msg = got;
    return 0;
}

u32_t sys_arch_mbox_tryfetch(sys_mbox_t *m, void **msg)
{
    uint32_t state = irq_save();
    void *got = NULL;
    u32_t result = SYS_MBOX_EMPTY;

    if (m->used) {
        got = take(m);
        result = 0;
    }
    irq_restore(state);
    if (msg)
        *msg = got;
    return result;
}

sys_thread_t sys_thread_new(const char *name, lwip_thread_fn fn, void *arg, int stacksize, int prio)
{
    (void)prio;
    return kthread_create(name, fn, arg, PRIO_KERNEL, (size_t)stacksize);
}
