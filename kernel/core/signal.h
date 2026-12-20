#ifndef PIMIX_CORE_SIGNAL_H
#define PIMIX_CORE_SIGNAL_H

#include <stdint.h>

#include "pimix/abi.h"

struct process;

#define SIG_BIT(sig) (1u << (sig))
// the two that a process can neither catch, block nor ignore
#define SIG_FIXED    (SIG_BIT(PIMIX_SIGKILL) | SIG_BIT(PIMIX_SIGSTOP))
#define SIG_STOPS    (SIG_BIT(PIMIX_SIGSTOP) | SIG_BIT(PIMIX_SIGTSTP) | SIG_BIT(PIMIX_SIGTTIN) | SIG_BIT(PIMIX_SIGTTOU))

// Starts the task that sends the signals asked for by interrupt handlers.
void signal_init(void);

// Sends a signal to one process; sig 0 sends nothing. Called by a task, with preemption
// disabled.
void signal_send(struct process *p, int sig);
// To every process of a group; returns how many there were.
int signal_send_group(int pgid, int sig);
// What kill() does: pid is a process, 0 for the caller's group, -1 for every process but
// init and the caller, or a group negated. Returns 0 or a negative errno value.
int signal_kill(int pid, int sig);

// The same from an interrupt handler: the signal is sent a moment later, by a task.
void signal_post_group(int pgid, int sig);
void signal_post(int pid, int sig);

// Whether a signal sent to the calling process would do nothing because it is ignored or
// blocked.
int signal_ignored_or_blocked(int sig);

// Acts on the signals waiting for the calling process, which is on its way back to its
// program: ends or stops it, or arranges for the program to run its handler first. interrupted
// is set if a system call has just failed with EINTR, which may then be made to run again;
// frame is the program's exception frame and a0 what the call's first argument was.
void signal_deliver(uint32_t *frame, int interrupted, uint32_t a0);
// Ends the calling process as a fault does, or runs its handler for the signal if it has one.
void signal_fault(int sig);

long signal_action(int sig, const struct pimix_sigaction *act, struct pimix_sigaction *old);
long signal_mask(int how, const uint32_t *set, uint32_t *old);
long signal_suspend(uint32_t mask);
long signal_return(void);
// Sends SIGALRM to the calling process after this many seconds, or never if 0; returns how
// many seconds an earlier request had left.
long signal_alarm(uint32_t seconds);

// For a process being made: start, as a copy of the parent's, and what a new program changes.
void signal_inherit(struct process *child, const struct process *parent);
void signal_exec(struct process *p);
// For a process that is ending.
void signal_release(struct process *p);

#endif
