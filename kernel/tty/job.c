// How terminals are tied to sessions and process groups.

#include <errno.h>
#include <string.h>

#include "core/process.h"
#include "core/signal.h"
#include "core/uaccess.h"
#include "fs/vfs.h"
#include "tty/tty.h"

void tty_job_signal(struct tty *tty, int sig)
{
    signal_post_group(tty->pgrp, sig);
}

struct tty *tty_job_controlling(void)
{
    return process_current()->ctty;
}

struct tty *tty_of_fd(int fd)
{
    return fd >= 0 && fd < FD_MAX ? tty_of_file(fs_context()->fd[fd]) : NULL;
}

int tty_job_check(struct tty *tty, int sig)
{
    struct process *p = process_current();

    if (p->ctty != tty || !tty->pgrp || p->pgid == tty->pgrp)
        return 0;
    // a process that will not be stopped gets an error for reading, and may write
    if (signal_ignored_or_blocked(sig))
        return sig == PIMIX_SIGTTIN ? -EIO : 0;
    signal_send_group(p->pgid, sig);
    return -EINTR;
}

void tty_job_open(struct tty *tty, uint32_t flags)
{
    struct process *p = process_current();

    if (!(flags & PIMIX_O_NOCTTY) && p->pid > 0 && p->sid == p->pid && !p->ctty && !tty->session)
        process_gain_terminal(tty);
}

int tty_job_ioctl(struct tty *tty, unsigned long request, void *arg)
{
    struct process *p = process_current();
    int32_t value;

    switch (request) {
    case PIMIX_TIOCGPGRP:
    case PIMIX_TIOCGSID:
        if (p->ctty != tty)
            return -ENOTTY;
        if (!user_writable(arg, sizeof value))
            return -EFAULT;
        value = request == PIMIX_TIOCGSID ? tty->session : tty->pgrp;
        memcpy(arg, &value, sizeof value);
        return 0;
    case PIMIX_TIOCSPGRP:
        if (p->ctty != tty)
            return -ENOTTY;
        if (!user_readable(arg, sizeof value))
            return -EFAULT;
        memcpy(&value, arg, sizeof value);
        if (value <= 0)
            return -EINVAL;
        if (process_group_session(value) != p->sid)
            return -EPERM;
        // a background process may not take the terminal unless it would not be stopped for it
        if (tty->pgrp && p->pgid != tty->pgrp && !signal_ignored_or_blocked(PIMIX_SIGTTOU)) {
            signal_send_group(p->pgid, PIMIX_SIGTTOU);
            return -EINTR;
        }
        tty->pgrp = value;
        return 0;
    case PIMIX_TIOCSCTTY:
        if (p->ctty == tty && tty->session == p->sid)
            return 0;
        if (p->sid != p->pid || p->ctty || tty->session)
            return -EPERM;
        process_gain_terminal(tty);
        return 0;
    case PIMIX_TIOCNOTTY:
        if (p->ctty != tty)
            return -ENOTTY;
        if (p->sid == p->pid)
            process_lose_terminal(tty);
        else
            p->ctty = NULL;
        return 0;
    default:
        return -ENOTTY;
    }
}
