// What the file layer and the file systems need from the rest of the kernel, for tests that
// run them on this machine.

#include "fs_stubs.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/uaccess.h"

struct fs_context context = { .umask = 022 };
struct fs_context *current_context = &context;
long blocks_live;
// the allocation that fails, counted down from here; 0 for none
long fail_at;
char logged[1024];

struct fs_context *fs_context(void)
{
    return current_context;
}

int64_t ktime_seconds(void)
{
    return 1767225600;
}

void *kmalloc(size_t size)
{
    if (fail_at && --fail_at == 0)
        return NULL;
    blocks_live++;
    return malloc(size);
}

void *kzalloc(size_t size)
{
    void *p = kmalloc(size);

    if (p)
        memset(p, 0, size);
    return p;
}

void kfree(void *p)
{
    if (p)
        blocks_live--;
    free(p);
}

void kprintf(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(logged + strlen(logged), sizeof logged - strlen(logged), fmt, ap);
    va_end(ap);
}

void kprintf_alert(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(logged + strlen(logged), sizeof logged - strlen(logged), fmt, ap);
    va_end(ap);
}

void kprintf_failure(uint32_t *shown, const char *fmt, ...)
{
    va_list ap;

    (void)shown;
    va_start(ap, fmt);
    vsnprintf(logged + strlen(logged), sizeof logged - strlen(logged), fmt, ap);
    va_end(ap);
}

size_t klog_read(uint32_t *pos, char *buf, size_t n)
{
    size_t have = strlen(logged), from = *pos < have ? *pos : have;
    size_t got = have - from < n ? have - from : n;

    memcpy(buf, logged + from, got);
    *pos = (uint32_t)(from + got);
    return got;
}

uint32_t klog_end(void)
{
    return (uint32_t)strlen(logged);
}

void klog_to_console(int on)
{
    (void)on;
}

void klog_listen(void (*fn)(int now))
{
    (void)fn;
}

int waitq_sleep(struct waitq *q, uint32_t ticks)
{
    (void)q;
    (void)ticks;
    printf("FAIL the code under test went to sleep, which nothing here would end\n");
    exit(1);
}

int waitq_sleep_signal(struct waitq *q, uint32_t ticks)
{
    return waitq_sleep(q, ticks);
}

void waitq_wake_all(struct waitq *q)
{
    (void)q;
}

void poll_notify(void)
{
}

struct cred current_cred;

const struct cred *cred_current(void)
{
    return &current_cred;
}

void waitq_wake_one(struct waitq *q)
{
    (void)q;
}

// One thread runs, so a lock is never found taken.
void mutex_lock(struct mutex *m)
{
    (void)m;
}

void mutex_unlock(struct mutex *m)
{
    (void)m;
}

struct task *kthread_create(const char *name, void (*fn)(void *), void *arg, unsigned priority, size_t stack_size)
{
    (void)name;
    (void)fn;
    (void)arg;
    (void)priority;
    (void)stack_size;
    return NULL;
}

void ksleep_ms(uint32_t ms)
{
    (void)ms;
}

uint32_t sched_ticks(void)
{
    return 0;
}

void sched_yield(void)
{
}

int user_readable(const void *p, size_t n)
{
    (void)n;
    return p != NULL;
}

int user_writable(const void *p, size_t n)
{
    (void)n;
    return p != NULL;
}
