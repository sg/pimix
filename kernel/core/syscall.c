#include "core/syscall.h"

#include <errno.h>
#include <signal.h>

#include "core/kprintf.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/uaccess.h"
#include "pimix/abi.h"
#include "pimix/syscall.h"

void user_return(void) __attribute__((noreturn));

typedef long (*syscall_fn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);

#define UNUSED4 uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5
#define IGNORE4 ((void)a2, (void)a3, (void)a4, (void)a5)

static long sys_exit(uint32_t code, uint32_t a1, UNUSED4)
{
    (void)a1;
    IGNORE4;
    process_exit(STATUS_EXITED(code));
}

static long sys_getpid(uint32_t a0, uint32_t a1, UNUSED4)
{
    (void)a0;
    (void)a1;
    IGNORE4;
    return process_current()->pid;
}

static long sys_getppid(uint32_t a0, uint32_t a1, UNUSED4)
{
    (void)a0;
    (void)a1;
    IGNORE4;
    return process_current()->parent->pid;
}

static long sys_brk(uint32_t addr, uint32_t a1, UNUSED4)
{
    (void)a1;
    IGNORE4;
    return (long)process_brk(addr);
}

static long sys_sched_yield(uint32_t a0, uint32_t a1, UNUSED4)
{
    (void)a0;
    (void)a1;
    IGNORE4;
    sched_yield();
    return 0;
}

static long sys_nanosleep(uint32_t req, uint32_t rem, UNUSED4)
{
    const struct pimix_timespec *ts = (const struct pimix_timespec *)req;

    (void)rem;
    IGNORE4;
    if (!user_readable(ts, sizeof *ts))
        return -EFAULT;
    if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000)
        return -EINVAL;
    // more than this many seconds would overflow the count of ticks
    if (ts->sec > 0x7fffffff / HZ - 1)
        return -EINVAL;

    uint32_t ticks = (uint32_t)ts->sec * HZ + ((uint32_t)ts->nsec + 1000000000 / HZ - 1) / (1000000000 / HZ);
    // one more, because the tick in progress may be nearly over
    if (ticks)
        ksleep_ticks(ticks + 1);
    return 0;
}

static long sys_waitpid(uint32_t pid, uint32_t status, uint32_t options, uint32_t a3, uint32_t a4, uint32_t a5)
{
    int *out = (int *)status;

    (void)a3;
    (void)a4;
    (void)a5;
    if (out && !user_writable(out, sizeof *out))
        return -EFAULT;
    return process_wait((int)pid, out, (int)options);
}

// Until there are files, what a program writes to its standard output or error goes to the
// kernel log.
static long sys_write(uint32_t fd, uint32_t buf, uint32_t n, uint32_t a3, uint32_t a4, uint32_t a5)
{
    const char *text = (const char *)buf;

    (void)a3;
    (void)a4;
    (void)a5;
    if (fd != 1 && fd != 2)
        return -EBADF;
    if (!user_readable(text, n))
        return -EFAULT;
    for (uint32_t done = 0; done < n; done += 200)
        kprintf("%.*s", (int)(n - done < 200 ? n - done : 200), text + done);
    return (long)n;
}

#ifdef PIMIX_SELFTEST_SYSCALL
static long sys_selftest(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5)
{
    return (long)(a0 + 2 * a1 + 3 * a2 + 4 * a3 + 5 * a4 + 6 * a5);
}
#endif

static const syscall_fn table[SYS_COUNT] = {
    [SYS_exit] = sys_exit,
    [SYS_waitpid] = sys_waitpid,
    [SYS_getpid] = sys_getpid,
    [SYS_getppid] = sys_getppid,
    [SYS_brk] = sys_brk,
    [SYS_sched_yield] = sys_sched_yield,
    [SYS_nanosleep] = sys_nanosleep,
    [SYS_write] = sys_write,
#ifdef PIMIX_SELFTEST_SYSCALL
    [SYS_selftest] = sys_selftest,
#endif
};

void syscall_entry(uint32_t *frame)
{
    struct task *t = current_task;
    // above the frame come s0-s15 and FPSCR if the program has used the FPU, a word of padding
    // if the processor had to align the stack, and then what the program had on its stack
    uint32_t *stacked = frame + 8;

    // a frame outside the program's memory can only come from a stack pointer gone astray
    if (!user_writable(frame, 8 * sizeof *frame)) {
        kprintf("pid %d (%s) killed: system call with its stack at %p\n", t->proc->pid, t->proc->name,
                (void *)frame);
        process_exit(STATUS_SIGNALED(SIGSEGV));
    }
    if (!(t->uregs.exc_return & 0x10))
        stacked += 18;
    if (frame[7] & (1u << 9))
        stacked += 1;

    uint32_t number = frame[4], a4 = 0, a5 = 0;
    if (user_readable(stacked, 2 * sizeof *stacked)) {
        a4 = stacked[0];
        a5 = stacked[1];
    }

    long result = -ENOSYS;
    if (number < SYS_COUNT && table[number]) {
        // No other task runs kernel code while this one does, except while it sleeps, which
        // is what keeps the kernel's own structures consistent.
        preempt_disable();
        result = table[number](frame[0], frame[1], frame[2], frame[3], a4, a5);
        preempt_enable();
    }
    frame[0] = (uint32_t)result;
    user_return();
}
