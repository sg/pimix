#include "core/syscall.h"

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>

#include "core/kprintf.h"
#include "core/ktime.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/uaccess.h"
#include "fs/vfs.h"
#include "pimix/abi.h"
#include "pimix/syscall.h"

void user_return(void) __attribute__((noreturn));

typedef long (*syscall_fn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);

#define ARG(n) uint32_t n __attribute__((unused))
#define SYSCALL(name) static long sys_##name(ARG(a0), ARG(a1), ARG(a2), ARG(a3), ARG(a4), ARG(a5))

// Every address a program passes is checked before the kernel uses it; these give 0 or the
// error to return.
static int path_ok(uint32_t path)
{
    long n = user_strnlen((const char *)path, PIMIX_PATH_MAX - 1);

    return n < 0 ? (int)n : 0;
}

static int read_ok(uint32_t p, size_t n)
{
    return !n || user_readable((const void *)p, n) ? 0 : -EFAULT;
}

static int write_ok(uint32_t p, size_t n)
{
    return !n || user_writable((void *)p, n) ? 0 : -EFAULT;
}

// An array of strings that ends with a NULL, as the arguments and environment of a program are.
static int vector_ok(uint32_t vector)
{
    const char *const *v = (const char *const *)vector;

    for (unsigned i = 0; v; i++) {
        if (i > PROC_ARGS_MAX / sizeof *v)
            return -E2BIG;
        if (!user_readable(&v[i], sizeof v[i]))
            return -EFAULT;
        if (!v[i])
            break;

        long n = user_strnlen(v[i], PROC_ARGS_MAX);
        if (n < 0)
            return n == -ENAMETOOLONG ? -E2BIG : (int)n;
    }
    return 0;
}

_Static_assert(FD_MAX == PIMIX_OPEN_MAX && PROC_ARGS_MAX == PIMIX_ARG_MAX, "limits told to programs differ from the kernel's");

static uint64_t pair(uint32_t low, uint32_t high)
{
    return ((uint64_t)high << 32) | low;
}

SYSCALL(exit)
{
    process_exit(STATUS_EXITED(a0));
}

SYSCALL(spawn)
{
    const struct pimix_spawn_action *actions = (const struct pimix_spawn_action *)a3;
    int err = path_ok(a0);

    if (!err)
        err = vector_ok(a1);
    if (!err)
        err = vector_ok(a2);
    if (!err && a4 > PIMIX_SPAWN_ACTIONS_MAX)
        err = -EINVAL;
    if (!err)
        err = read_ok(a3, a4 * sizeof *actions);
    for (uint32_t i = 0; !err && i < a4; i++) {
        if (actions[i].op == PIMIX_SPAWN_OPEN)
            err = path_ok((uint32_t)actions[i].path);
        else if (actions[i].op != PIMIX_SPAWN_CLOSE && actions[i].op != PIMIX_SPAWN_DUP2)
            err = -EINVAL;
    }
    if (err)
        return err;
    return process_spawn((const char *)a0, (const char *const *)a1, (const char *const *)a2, actions, a4);
}

SYSCALL(vfork)
{
    return process_vfork();
}

SYSCALL(execve)
{
    int err = path_ok(a0);

    if (!err)
        err = vector_ok(a1);
    if (!err)
        err = vector_ok(a2);
    if (!err)
        err = process_exec((const char *)a0, (const char *const *)a1, (const char *const *)a2);
    if (err)
        return err;
    // the program that made the call is gone, and with it the place for a result
    preempt_enable();
    user_return();
}

SYSCALL(waitpid)
{
    if (a1 && !user_writable((void *)a1, sizeof(int)))
        return -EFAULT;
    return process_wait((int)a0, (int *)a1, (int)a2);
}

SYSCALL(getpid)
{
    return process_current()->pid;
}

SYSCALL(getppid)
{
    return process_current()->parent->pid;
}

SYSCALL(brk)
{
    return (long)process_brk(a0);
}

SYSCALL(sched_yield)
{
    sched_yield();
    return 0;
}

SYSCALL(nanosleep)
{
    const struct pimix_timespec *ts = (const struct pimix_timespec *)a0;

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

SYSCALL(clock_gettime)
{
    struct pimix_timespec *ts = (struct pimix_timespec *)a1;
    uint64_t us;

    if (!user_writable(ts, sizeof *ts))
        return -EFAULT;
    if (a0 == PIMIX_CLOCK_REALTIME)
        us = ktime_real_us();
    else if (a0 == PIMIX_CLOCK_MONOTONIC)
        us = ktime_monotonic_us();
    else
        return -EINVAL;
    ts->sec = (int64_t)(us / 1000000);
    ts->nsec = (int32_t)(us % 1000000) * 1000;
    ts->unused = 0;
    return 0;
}

SYSCALL(clock_settime)
{
    const struct pimix_timespec *ts = (const struct pimix_timespec *)a1;

    if (!user_readable(ts, sizeof *ts))
        return -EFAULT;
    if (a0 != PIMIX_CLOCK_REALTIME || ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000)
        return -EINVAL;
    ktime_set((uint64_t)ts->sec * 1000000 + (uint32_t)ts->nsec / 1000);
    return 0;
}

SYSCALL(times)
{
    _Static_assert(PIMIX_CLK_TCK == HZ, "times() counts the scheduler's ticks");

    if (a0) {
        if (!user_writable((void *)a0, sizeof(struct pimix_tms)))
            return -EFAULT;
        process_times((struct pimix_tms *)a0);
    }
    return (long)(sched_ticks() & 0x7fffffff);
}

SYSCALL(openat)
{
    int err = path_ok(a1);

    return err ? err : vfs_openat((int)a0, (const char *)a1, a2, a3);
}

SYSCALL(close)
{
    return vfs_close((int)a0);
}

SYSCALL(read)
{
    int err = write_ok(a1, a2);

    return err ? err : vfs_read((int)a0, (void *)a1, a2);
}

SYSCALL(write)
{
    int err = read_ok(a1, a2);
    long done = err ? err : vfs_write((int)a0, (const void *)a1, a2);

    // A program that goes on writing to a pipe after its reader has gone would never stop,
    // so it is ended as SIGPIPE ends one, unless it has asked for the error instead.
    if (done == -EPIPE && !(current_task->proc->sig_ignored & (1u << SIGPIPE)))
        process_exit(STATUS_SIGNALED(SIGPIPE));
    return done;
}

// pread() and pwrite() take the offset as two words, low then high.
SYSCALL(pread)
{
    int err = write_ok(a1, a2);

    return err ? err : vfs_pread((int)a0, (void *)a1, a2, pair(a3, a4));
}

SYSCALL(pwrite)
{
    int err = read_ok(a1, a2);

    return err ? err : vfs_pwrite((int)a0, (const void *)a1, a2, pair(a3, a4));
}

// The offset is passed by address, and the new position comes back the same way.
SYSCALL(lseek)
{
    if (!user_writable((void *)a1, sizeof(int64_t)))
        return -EFAULT;
    return vfs_lseek((int)a0, (int64_t *)a1, (int)a2);
}

SYSCALL(fstat)
{
    if (!user_writable((void *)a1, sizeof(struct pimix_stat)))
        return -EFAULT;
    return vfs_fstat((int)a0, (struct pimix_stat *)a1);
}

SYSCALL(fstatat)
{
    int err = path_ok(a1);

    if (!err && !user_writable((void *)a2, sizeof(struct pimix_stat)))
        err = -EFAULT;
    return err ? err : vfs_statat((int)a0, (const char *)a1, a3, (struct pimix_stat *)a2);
}

SYSCALL(dup)
{
    return vfs_dup((int)a0, 0, 0);
}

SYSCALL(dup2)
{
    return vfs_dup2((int)a0, (int)a1);
}

SYSCALL(pipe)
{
    if (!user_writable((void *)a0, 2 * sizeof(int)))
        return -EFAULT;
    return vfs_pipe((int *)a0);
}

SYSCALL(fcntl)
{
    return vfs_fcntl((int)a0, (int)a1, a2);
}

// What the third argument means depends on the device, which is what checks it.
SYSCALL(ioctl)
{
    return vfs_ioctl((int)a0, a1, (void *)a2);
}

SYSCALL(getdents)
{
    int err = write_ok(a1, a2);

    return err ? err : vfs_getdents((int)a0, (void *)a1, a2);
}

SYSCALL(chdir)
{
    int err = path_ok(a0);

    return err ? err : vfs_chdir((const char *)a0);
}

SYSCALL(fchdir)
{
    return vfs_fchdir((int)a0);
}

SYSCALL(getcwd)
{
    int err = write_ok(a0, a1);

    return err ? err : vfs_getcwd((char *)a0, a1);
}

SYSCALL(mkdirat)
{
    int err = path_ok(a1);

    return err ? err : vfs_mkdirat((int)a0, (const char *)a1, a2);
}

SYSCALL(unlinkat)
{
    int err = path_ok(a1);

    if (!err && (a2 & ~(uint32_t)PIMIX_AT_REMOVEDIR))
        err = -EINVAL;
    return err ? err : vfs_unlinkat((int)a0, (const char *)a1, a2);
}

SYSCALL(renameat)
{
    int err = path_ok(a1);

    if (!err)
        err = path_ok(a3);
    return err ? err : vfs_renameat((int)a0, (const char *)a1, (int)a2, (const char *)a3);
}

SYSCALL(linkat)
{
    int err = path_ok(a1);

    if (!err)
        err = path_ok(a3);
    if (!err && (a4 & ~(uint32_t)(PIMIX_AT_SYMLINK_FOLLOW | PIMIX_AT_EMPTY_PATH)))
        err = -EINVAL;
    return err ? err : vfs_linkat((int)a0, (const char *)a1, (int)a2, (const char *)a3, a4);
}

SYSCALL(symlinkat)
{
    int err = path_ok(a0);

    if (!err)
        err = path_ok(a2);
    return err ? err : vfs_symlinkat((const char *)a0, (int)a1, (const char *)a2);
}

SYSCALL(readlinkat)
{
    int err = path_ok(a1);

    if (!err)
        err = write_ok(a2, a3);
    return err ? err : vfs_readlinkat((int)a0, (const char *)a1, (char *)a2, a3);
}

SYSCALL(fchmodat)
{
    int err = path_ok(a1);

    return err ? err : vfs_chmodat((int)a0, (const char *)a1, a2, a3);
}

SYSCALL(fchownat)
{
    int err = path_ok(a1);

    return err ? err : vfs_chownat((int)a0, (const char *)a1, a2, a3, a4);
}

SYSCALL(utimensat)
{
    int err = path_ok(a1);

    if (!err && a2)
        err = read_ok(a2, 2 * sizeof(struct pimix_timespec));
    return err ? err : vfs_utimensat((int)a0, (const char *)a1, (const struct pimix_timespec *)a2, a3);
}

// The length is two words, low then high.
SYSCALL(truncate)
{
    int err = path_ok(a0);

    return err ? err : vfs_truncate((const char *)a0, pair(a1, a2));
}

SYSCALL(ftruncate)
{
    return vfs_ftruncate((int)a0, pair(a1, a2));
}

SYSCALL(faccessat)
{
    int err = path_ok(a1);

    return err ? err : vfs_accessat((int)a0, (const char *)a1, (int)a2, a3);
}

SYSCALL(umask)
{
    struct fs_context *c = fs_context();
    uint32_t old = c->umask;

    c->umask = a0 & 0777;
    return (long)old;
}

SYSCALL(mknodat)
{
    uint32_t type = a2 & S_IFMT;
    int err = path_ok(a1);

    if (!type)
        type = S_IFREG;
    if (!err && type != S_IFREG && type != S_IFCHR && type != S_IFBLK && type != S_IFIFO)
        err = -EINVAL;
    return err ? err : vfs_mknodat((int)a0, (const char *)a1, type | (a2 & 07777 & ~fs_context()->umask), a3);
}

// Nothing is kept anywhere that a sync would have to write out yet.
SYSCALL(sync)
{
    return 0;
}

// Every process runs as the superuser for now.
SYSCALL(getid)
{
    return 0;
}

SYSCALL(setid)
{
    return a0 == 0 ? 0 : -EPERM;
}

// Signals cannot yet run a function in the program: one is either left to end the process or
// ignored.
SYSCALL(sigaction)
{
    struct process *p = current_task->proc;
    const struct pimix_sigaction *act = (const struct pimix_sigaction *)a1;
    struct pimix_sigaction *old = (struct pimix_sigaction *)a2;
    uint32_t bit = 1u << (a0 & 31);
    uint32_t was = (p->sig_ignored & bit) ? PIMIX_SIG_IGN : PIMIX_SIG_DFL;

    if (a0 < 1 || a0 >= PIMIX_NSIG)
        return -EINVAL;
    if ((act && !user_readable(act, sizeof *act)) || (old && !user_writable(old, sizeof *old)))
        return -EFAULT;
    if (act) {
        if (a0 == SIGKILL || a0 == SIGSTOP)
            return -EINVAL;
        if (act->handler != PIMIX_SIG_DFL && act->handler != PIMIX_SIG_IGN)
            return -ENOSYS;
        if (act->handler == PIMIX_SIG_IGN)
            p->sig_ignored |= bit;
        else
            p->sig_ignored &= ~bit;
    }
    if (old) {
        memset(old, 0, sizeof *old);
        old->handler = was;
    }
    return 0;
}

static char hostname[PIMIX_HOST_NAME_MAX + 1] = "pimix";

SYSCALL(uname)
{
    struct pimix_utsname *u = (struct pimix_utsname *)a0;

    if (!user_writable(u, sizeof *u))
        return -EFAULT;
    memset(u, 0, sizeof *u);
    strcpy(u->sysname, "Pimix");
    strcpy(u->nodename, hostname);
    strncpy(u->release, PIMIX_VERSION, sizeof u->release - 1);
    strcpy(u->version, __DATE__);
    strcpy(u->machine, "rp2350");
    return 0;
}

SYSCALL(sethostname)
{
    if (a1 > PIMIX_HOST_NAME_MAX)
        return -EINVAL;
    if (read_ok(a0, a1))
        return -EFAULT;
    memcpy(hostname, (const char *)a0, a1);
    hostname[a1] = 0;
    return 0;
}

#ifdef PIMIX_SELFTEST_SYSCALL
SYSCALL(selftest)
{
    return (long)(a0 + 2 * a1 + 3 * a2 + 4 * a3 + 5 * a4 + 6 * a5);
}
#endif

static const syscall_fn table[SYS_COUNT] = {
    [SYS_exit] = sys_exit,
    [SYS_spawn] = sys_spawn,
    [SYS_vfork] = sys_vfork,
    [SYS_execve] = sys_execve,
    [SYS_waitpid] = sys_waitpid,
    [SYS_getpid] = sys_getpid,
    [SYS_getppid] = sys_getppid,
    [SYS_brk] = sys_brk,
    [SYS_sched_yield] = sys_sched_yield,
    [SYS_nanosleep] = sys_nanosleep,
    [SYS_clock_gettime] = sys_clock_gettime,
    [SYS_clock_settime] = sys_clock_settime,
    [SYS_times] = sys_times,
    [SYS_openat] = sys_openat,
    [SYS_close] = sys_close,
    [SYS_read] = sys_read,
    [SYS_write] = sys_write,
    [SYS_lseek] = sys_lseek,
    [SYS_fstat] = sys_fstat,
    [SYS_fstatat] = sys_fstatat,
    [SYS_dup] = sys_dup,
    [SYS_dup2] = sys_dup2,
    [SYS_pipe] = sys_pipe,
    [SYS_fcntl] = sys_fcntl,
    [SYS_ioctl] = sys_ioctl,
    [SYS_getdents] = sys_getdents,
    [SYS_chdir] = sys_chdir,
    [SYS_fchdir] = sys_fchdir,
    [SYS_getcwd] = sys_getcwd,
    [SYS_mkdirat] = sys_mkdirat,
    [SYS_unlinkat] = sys_unlinkat,
    [SYS_renameat] = sys_renameat,
    [SYS_linkat] = sys_linkat,
    [SYS_symlinkat] = sys_symlinkat,
    [SYS_readlinkat] = sys_readlinkat,
    [SYS_fchmodat] = sys_fchmodat,
    [SYS_fchownat] = sys_fchownat,
    [SYS_utimensat] = sys_utimensat,
    [SYS_truncate] = sys_truncate,
    [SYS_ftruncate] = sys_ftruncate,
    [SYS_faccessat] = sys_faccessat,
    [SYS_umask] = sys_umask,
    [SYS_mknodat] = sys_mknodat,
    [SYS_sync] = sys_sync,
    [SYS_pread] = sys_pread,
    [SYS_pwrite] = sys_pwrite,
    [SYS_getuid] = sys_getid,
    [SYS_geteuid] = sys_getid,
    [SYS_getgid] = sys_getid,
    [SYS_getegid] = sys_getid,
    [SYS_setuid] = sys_setid,
    [SYS_setgid] = sys_setid,
    [SYS_sigaction] = sys_sigaction,
    [SYS_uname] = sys_uname,
    [SYS_sethostname] = sys_sethostname,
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
