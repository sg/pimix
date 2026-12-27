#include "core/syscall.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "core/arch.h"
#include "core/kprintf.h"
#include "core/ktime.h"
#include "core/process.h"
#include "core/sched.h"
#include "core/signal.h"
#include "core/uaccess.h"
#include "drivers/power.h"
#include "fs/poll.h"
#include "fs/vfs.h"
#ifdef PIMIX_NETWORK
#include "net/socket.h"
#endif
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
    const struct pimix_spawn_attr *attr = (const struct pimix_spawn_attr *)a5;
    int err = path_ok(a0);

    if (!err)
        err = vector_ok(a1);
    if (!err)
        err = vector_ok(a2);
    if (!err && a4 > PIMIX_SPAWN_ACTIONS_MAX)
        err = -EINVAL;
    if (!err)
        err = read_ok(a3, a4 * sizeof *actions);
    if (!err && attr)
        err = read_ok(a5, sizeof *attr);
    for (uint32_t i = 0; !err && i < a4; i++) {
        if (actions[i].op == PIMIX_SPAWN_OPEN)
            err = path_ok((uint32_t)actions[i].path);
        else if (actions[i].op != PIMIX_SPAWN_CLOSE && actions[i].op != PIMIX_SPAWN_DUP2)
            err = -EINVAL;
    }
    if (err)
        return err;
    return process_spawn((const char *)a0, (const char *const *)a1, (const char *const *)a2, actions, a4, attr);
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
    if (current_task->signal_due)
        signal_deliver((uint32_t *)current_task->uregs.psp, 0, 0);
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
    static struct waitq nobody = WAITQ_INIT(nobody);
    const struct pimix_timespec *ts = (const struct pimix_timespec *)a0;
    struct pimix_timespec *left = (struct pimix_timespec *)a1;

    if (!user_readable(ts, sizeof *ts) || (left && !user_writable(left, sizeof *left)))
        return -EFAULT;
    if (ts->sec < 0 || ts->nsec < 0 || ts->nsec >= 1000000000)
        return -EINVAL;
    // more than this many seconds would overflow the count of ticks
    if (ts->sec > 0x7fffffff / HZ - 1)
        return -EINVAL;

    struct process *p = current_task->proc;
    uint32_t ticks = (uint32_t)ts->sec * HZ + ((uint32_t)ts->nsec + 1000000000 / HZ - 1) / (1000000000 / HZ);
    uint32_t now = sched_ticks();

    if (!ticks)
        return 0;
    if (p->sys_is_restart) {
        // a sleep that was only stopped and continued ends when it was first going to
        ticks = (int32_t)(p->sleep_until - now) > 0 ? p->sleep_until - now : 0;
        if (!ticks)
            return 0;
    } else {
        // one more, because the tick in progress may be nearly over
        ticks++;
        p->sleep_until = now + ticks;
    }

    uint32_t state = irq_save();
    int woken = waitq_sleep_signal(&nobody, ticks);
    irq_restore(state);
    if (woken != -EINTR)
        return 0;

    // once a handler has run the sleep is over, and the caller is told how much was left
    uint32_t rest = (int32_t)(p->sleep_until - sched_ticks()) > 0 ? p->sleep_until - sched_ticks() : 0;
    p->sys_no_restart = 1;
    if (left) {
        left->sec = rest / HZ;
        left->nsec = (int32_t)(rest % HZ) * (1000000000 / HZ);
    }
    return -EINTR;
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
    if (!cred_root())
        return -EPERM;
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

    // by default this ends a program that goes on writing to a pipe after its reader has gone
    if (done == -EPIPE)
        signal_send(current_task->proc, PIMIX_SIGPIPE);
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

SYSCALL(sync)
{
    return vfs_sync();
}

SYSCALL(fsync)
{
    return vfs_fsync((int)a0);
}

// The source, the kind of file system and the options may each be left out.
SYSCALL(mount)
{
    int err = path_ok(a1);

    if (!err && a0)
        err = path_ok(a0);
    if (!err && a2)
        err = path_ok(a2);
    if (!err && a4)
        err = path_ok(a4);
    return err ? err : vfs_mount_at((const char *)a0, (const char *)a1, (const char *)a2, a3, (const char *)a4);
}

SYSCALL(umount)
{
    int err = path_ok(a0);

    return err ? err : vfs_umount((const char *)a0);
}

SYSCALL(statfs)
{
    int err = path_ok(a0);

    if (!err)
        err = write_ok(a1, sizeof(struct pimix_statfs));
    return err ? err : vfs_statfs((const char *)a0, (struct pimix_statfs *)a1);
}

SYSCALL(getuid)
{
    return (long)cred_current()->uid;
}

SYSCALL(geteuid)
{
    return (long)cred_current()->euid;
}

SYSCALL(getgid)
{
    return (long)cred_current()->gid;
}

SYSCALL(getegid)
{
    return (long)cred_current()->egid;
}

// Root becomes whoever it says, for good. Anyone else can only stop acting as the user of a
// set-user-id program and go back to being the user who started it.
SYSCALL(setuid)
{
    struct cred *c = &current_task->proc->cred;

    if (c->euid == 0)
        c->uid = a0;
    else if (a0 != c->uid)
        return -EPERM;
    c->euid = c->suid = a0;
    return 0;
}

SYSCALL(setgid)
{
    struct cred *c = &current_task->proc->cred;

    if (c->euid == 0)
        c->gid = a0;
    else if (a0 != c->gid)
        return -EPERM;
    c->egid = c->sgid = a0;
    return 0;
}

// Sets the real, effective and saved id, in that order; all ones leaves one as it is. Any but
// root can only choose from the three it has.
static long set_three(uint32_t *real, uint32_t *effective, uint32_t *saved, const uint32_t to[3])
{
    for (int i = 0; i < 3 && !cred_root(); i++) {
        if (to[i] != UINT32_MAX && to[i] != *real && to[i] != *effective && to[i] != *saved)
            return -EPERM;
    }
    if (to[0] != UINT32_MAX)
        *real = to[0];
    if (to[1] != UINT32_MAX)
        *effective = to[1];
    if (to[2] != UINT32_MAX)
        *saved = to[2];
    return 0;
}

SYSCALL(setresuid)
{
    struct cred *c = &current_task->proc->cred;

    return set_three(&c->uid, &c->euid, &c->suid, (const uint32_t[]){ a0, a1, a2 });
}

SYSCALL(setresgid)
{
    struct cred *c = &current_task->proc->cred;

    return set_three(&c->gid, &c->egid, &c->sgid, (const uint32_t[]){ a0, a1, a2 });
}

SYSCALL(setgroups)
{
    struct cred *c = &current_task->proc->cred;

    if (c->euid != 0)
        return -EPERM;
    if (a0 > CRED_GROUPS_MAX)
        return -EINVAL;
    if (read_ok(a1, a0 * sizeof(uint32_t)))
        return -EFAULT;
    memcpy(c->groups, (const void *)a1, a0 * sizeof(uint32_t));
    c->group_count = a0;
    return 0;
}

// With room for none, says how many there are.
SYSCALL(getgroups)
{
    const struct cred *c = cred_current();

    if (a0 == 0)
        return (long)c->group_count;
    if (a0 < c->group_count)
        return -EINVAL;
    if (write_ok(a1, c->group_count * sizeof(uint32_t)))
        return -EFAULT;
    memcpy((void *)a1, c->groups, c->group_count * sizeof(uint32_t));
    return (long)c->group_count;
}

// Signals cannot yet run a function in the program: one is either left to end the process or
// ignored.
SYSCALL(sigaction)
{
    const struct pimix_sigaction *act = (const struct pimix_sigaction *)a1;
    struct pimix_sigaction *old = (struct pimix_sigaction *)a2;

    if ((act && !user_readable(act, sizeof *act)) || (old && !user_writable(old, sizeof *old)))
        return -EFAULT;
    return signal_action((int)a0, act, old);
}

SYSCALL(sigreturn)
{
    return signal_return();
}

SYSCALL(kill)
{
    return signal_kill((int)a0, (int)a1);
}

SYSCALL(sigprocmask)
{
    if ((a1 && !user_readable((void *)a1, 4)) || (a2 && !user_writable((void *)a2, 4)))
        return -EFAULT;
    return signal_mask((int)a0, (const uint32_t *)a1, (uint32_t *)a2);
}

SYSCALL(sigpending)
{
    struct process *p = current_task->proc;

    if (!user_writable((void *)a0, 4))
        return -EFAULT;
    *(uint32_t *)a0 = p->sig_pending & p->sig_blocked;
    return 0;
}

SYSCALL(sigsuspend)
{
    if (!user_readable((void *)a0, 4))
        return -EFAULT;
    return signal_suspend(*(const uint32_t *)a0);
}

SYSCALL(alarm)
{
    return signal_alarm(a0);
}

SYSCALL(setpgid)
{
    return process_setpgid((int)a0, (int)a1);
}

SYSCALL(getpgid)
{
    return process_getpgid((int)a0);
}

SYSCALL(setsid)
{
    return process_setsid();
}

SYSCALL(getsid)
{
    return process_getsid((int)a0);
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

// long enough to read what the kernel said was lost, before the screen goes dark
#define LOST_SECONDS 10u

SYSCALL(reboot)
{
    if (a0 > PIMIX_REBOOT_BOOTSEL)
        return -EINVAL;
    if (!cred_root())
        return -EPERM;
    // whoever stops the machine sees what is said about it from here on, such as data that was lost
    klog_to_console(1);
    if (vfs_shutdown()) {
        kprintf("Not all that was written has reached the card. Going on in %u seconds.\n", LOST_SECONDS);
        ksleep_ms(LOST_SECONDS * 1000);
    }
#if PIMIX_MEASURE
    process_measure_all();
#endif
    power_stop((int)a0);
}

SYSCALL(sethostname)
{
    if (a1 > PIMIX_HOST_NAME_MAX)
        return -EINVAL;
    if (!cred_root())
        return -EPERM;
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

SYSCALL(poll)
{
    int err = a1 > PIMIX_OPEN_MAX ? -EINVAL : write_ok(a0, a1 * sizeof(struct pimix_pollfd));

    return err ? err : vfs_poll((struct pimix_pollfd *)a0, a1, (int)a2);
}

#ifdef PIMIX_NETWORK
// Where a call stores an address, and the word that says how much room there is for it and
// then how long it was; both may be NULL.
static int address_ok(uint32_t address, uint32_t size)
{
    if (!address)
        return 0;
    if (!user_writable((void *)size, sizeof(uint32_t)))
        return -EFAULT;
    return write_ok(address, *(uint32_t *)size);
}

SYSCALL(socket)
{
    return sock_create((int)a0, (int)a1, (int)a2);
}

SYSCALL(bind)
{
    int err = read_ok(a1, a2);

    return err ? err : sock_bind((int)a0, (const struct pimix_sockaddr_in *)a1, a2);
}

SYSCALL(connect)
{
    int err = read_ok(a1, a2);

    return err ? err : sock_connect((int)a0, (const struct pimix_sockaddr_in *)a1, a2);
}

SYSCALL(listen)
{
    return sock_listen((int)a0, (int)a1);
}

SYSCALL(accept)
{
    int err = address_ok(a1, a2);

    return err ? err : sock_accept((int)a0, (void *)a1, (uint32_t *)a2, (int)a3);
}

SYSCALL(sendto)
{
    int err = read_ok(a1, a2);
    long done;

    if (!err && a4)
        err = read_ok(a4, a5);
    done = err ? err : sock_sendto((int)a0, (const void *)a1, a2, (int)a3, (const struct pimix_sockaddr_in *)a4, a5);
    if (done == -EPIPE && !(a3 & PIMIX_MSG_NOSIGNAL))
        signal_send(current_task->proc, PIMIX_SIGPIPE);
    return done;
}

SYSCALL(recvfrom)
{
    int err = write_ok(a1, a2);

    if (!err)
        err = address_ok(a4, a5);
    return err ? err : sock_recvfrom((int)a0, (void *)a1, a2, (int)a3, (void *)a4, (uint32_t *)a5);
}

SYSCALL(shutdown)
{
    return sock_shutdown((int)a0, (int)a1);
}

SYSCALL(getsockname)
{
    int err = a1 ? address_ok(a1, a2) : -EFAULT;

    return err ? err : sock_name((int)a0, (void *)a1, (uint32_t *)a2, 0);
}

SYSCALL(getpeername)
{
    int err = a1 ? address_ok(a1, a2) : -EFAULT;

    return err ? err : sock_name((int)a0, (void *)a1, (uint32_t *)a2, 1);
}

SYSCALL(setsockopt)
{
    int err = a3 && a4 ? read_ok(a3, a4) : -EFAULT;

    return err ? err : sock_setopt((int)a0, (int)a1, (int)a2, (const void *)a3, a4);
}

SYSCALL(getsockopt)
{
    int err = a3 ? address_ok(a3, a4) : -EFAULT;

    return err ? err : sock_getopt((int)a0, (int)a1, (int)a2, (void *)a3, (uint32_t *)a4);
}

SYSCALL(resolve)
{
    long n = user_strnlen((const char *)a0, 255);
    int err = n < 0 ? (int)n : write_ok(a1, sizeof(uint32_t));

    return err ? err : sock_resolve((const char *)a0, (uint32_t *)a1);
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
    [SYS_poll] = sys_poll,
#ifdef PIMIX_NETWORK
    [SYS_socket] = sys_socket,
    [SYS_bind] = sys_bind,
    [SYS_connect] = sys_connect,
    [SYS_listen] = sys_listen,
    [SYS_accept] = sys_accept,
    [SYS_sendto] = sys_sendto,
    [SYS_recvfrom] = sys_recvfrom,
    [SYS_shutdown] = sys_shutdown,
    [SYS_getsockname] = sys_getsockname,
    [SYS_getpeername] = sys_getpeername,
    [SYS_setsockopt] = sys_setsockopt,
    [SYS_getsockopt] = sys_getsockopt,
    [SYS_resolve] = sys_resolve,
#endif
    [SYS_setgroups] = sys_setgroups,
    [SYS_getgroups] = sys_getgroups,
    [SYS_setresuid] = sys_setresuid,
    [SYS_setresgid] = sys_setresgid,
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
    [SYS_fsync] = sys_fsync,
    [SYS_mount] = sys_mount,
    [SYS_umount] = sys_umount,
    [SYS_statfs] = sys_statfs,
    [SYS_pread] = sys_pread,
    [SYS_pwrite] = sys_pwrite,
    [SYS_getuid] = sys_getuid,
    [SYS_geteuid] = sys_geteuid,
    [SYS_getgid] = sys_getgid,
    [SYS_getegid] = sys_getegid,
    [SYS_setuid] = sys_setuid,
    [SYS_setgid] = sys_setgid,
    [SYS_sigaction] = sys_sigaction,
    [SYS_sigreturn] = sys_sigreturn,
    [SYS_kill] = sys_kill,
    [SYS_sigprocmask] = sys_sigprocmask,
    [SYS_sigpending] = sys_sigpending,
    [SYS_sigsuspend] = sys_sigsuspend,
    [SYS_alarm] = sys_alarm,
    [SYS_setpgid] = sys_setpgid,
    [SYS_getpgid] = sys_getpgid,
    [SYS_setsid] = sys_setsid,
    [SYS_getsid] = sys_getsid,
    [SYS_uname] = sys_uname,
    [SYS_sethostname] = sys_sethostname,
    [SYS_reboot] = sys_reboot,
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
        process_exit(STATUS_SIGNALED(PIMIX_SIGSEGV));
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
    uint32_t a0 = frame[0];
    // No other task runs kernel code while this one does, except while it sleeps, which is
    // what keeps the kernel's own structures consistent.
    preempt_disable();
    t->proc->sys_no_restart = 0;
    t->proc->sys_is_restart = t->proc->sys_restarted;
    t->proc->sys_restarted = 0;
    if (number < SYS_COUNT && table[number])
        result = table[number](a0, frame[1], frame[2], frame[3], a4, a5);
    // sigreturn() has put back the frame of the code a handler interrupted, whose r0 is not
    // this call's to set
    if (number == SYS_sigreturn && result == 0)
        frame = (uint32_t *)t->uregs.psp;
    else
        frame[0] = (uint32_t)result;
    if (t->signal_due)
        signal_deliver(frame, number != SYS_sigreturn && result == -EINTR, a0);
    preempt_enable();
    user_return();
}
