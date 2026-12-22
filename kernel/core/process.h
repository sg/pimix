#ifndef PIMIX_CORE_PROCESS_H
#define PIMIX_CORE_PROCESS_H

#include <stddef.h>
#include <stdint.h>

#include "core/cred.h"
#include "core/list.h"
#include "core/sched.h"
#include "core/timer.h"
#include "fs/vfs.h"
#include "pimix/abi.h"

#define PROC_NAME_MAX  16
// the most its argument and environment strings, and the pointers to them, may come to
#define PROC_ARGS_MAX  32768
// brk() leaves at least this much between the heap and the stack pointer
#define PROC_STACK_GAP 1024

// How a process ended, as waitpid() reports it.
#define STATUS_EXITED(code)   (((code) & 0xff) << 8)
#define STATUS_SIGNALED(sig)  ((sig) & 0x7f)
#define STATUS_STOPPED(sig)   ((((sig) & 0xff) << 8) | 0x7f)
#define STATUS_CONTINUED      0xffff

enum proc_state { PROC_ALIVE, PROC_ZOMBIE };

// What the fault handler leaves for the task to report once it is back in thread mode.
struct fault_note {
    uint32_t cfsr;
    uint32_t address;
    uint32_t pc;
    uint8_t exception;
    uint8_t has_address;
};

struct program;

struct process {
    struct list all;
    struct list children;
    struct list sibling;
    struct process *parent;
    struct task *task;
    // where the process sleeps in waitpid()
    struct waitq child_wait;
    int pid;
    int exit_status;
    uint8_t state;
    // one block of the pool: data, bss, heap growing up, stack growing down
    uint8_t *block;
    size_t block_size;
    // the text in the pool, for a file that could not be run from where it lay
    void *text_copy;
    size_t text_size;
    // the whole executable file in the pool, for one whose bytes are not in flash
    struct program *program;
    // how large a piece of the pool the last program it tried to start was refused, or 0
    size_t refused;
    // for a process made by vfork() that has not yet run a program of its own: the parent,
    // whose memory it is running in and who sleeps until it has stopped doing so
    struct process *lender;
    struct fs_context fs;
    struct cred cred;
    // its process group and session, and the terminal that sends them signals
    int pgid;
    int sid;
    struct tty *ctty;
    // signals that have arrived and not been acted on, and those held back for now
    uint32_t sig_pending;
    uint32_t sig_blocked;
    // the mask sigsuspend() replaced, to be put back when sig_restore is set
    uint32_t sig_saved;
    struct pimix_sigaction sig_action[PIMIX_NSIG];
    // the signal that stopped the process, or 0, and what waitpid() has yet to tell the parent
    uint8_t stopped;
    uint8_t stop_reported;
    uint8_t continued;
    uint8_t sig_restore;
    // set by a system call that is not made again once a handler has run for the signal that
    // interrupted it
    uint8_t sys_no_restart;
    // the system call now being made is one that a signal interrupted and no handler ran
    // for, begun again; and whether the next one will be
    uint8_t sys_is_restart;
    uint8_t sys_restarted;
    // when the sleep that was interrupted is due to end
    uint32_t sleep_until;
    struct waitq stop_wait;
    struct ktimer alarm;
    uint32_t alarm_at;
    // ticks run by the children that have been waited for, and their children
    uint32_t child_ticks;
    // ticks run by the process itself, known here once it has ended
    uint32_t ticks;
    uint32_t brk_min;
    uint32_t brk;
    struct fault_note fault;
    char name[PROC_NAME_MAX];
};

struct tty;

void process_init(void);
struct proc_text;
// The text of /proc/processes: a line for each process.
void process_show(struct proc_text *t);
// The process with this id, or NULL.
struct process *process_find(int pid);
int process_is_init(const struct process *p);
// Calls fn for every process, including those that have ended and not been waited for.
void process_each(void (*fn)(struct process *p, void *arg), void *arg);
// What setpgid(), getpgid(), setsid() and getsid() do; pid 0 is the caller.
int process_setpgid(int pid, int pgid);
int process_getpgid(int pid);
int process_setsid(void);
int process_getsid(int pid);
// The session that the processes of a group belong to, or -1 if the group has none.
int process_group_session(int pgid);
// Makes a terminal the controlling terminal of the calling process's session, with the
// caller's group in its foreground.
void process_gain_terminal(struct tty *tty);
// Takes a terminal away from the session it controls, as when the session's leader ends.
void process_lose_terminal(struct tty *tty);
// The calling task's process, which for a task of the kernel's own is process 0.
struct process *process_current(void);

// Starts a program from the bytes of its executable file, which must stay where they are for
// as long as it runs, as a child of the caller; returns its process id or a negative errno
// value.
int process_spawn_image(const char *name, const uint8_t *image, size_t size, const char *const argv[],
                        const char *const envp[]);
// Starts the program in the file at path, as posix_spawn() does: the new process has the
// caller's open files and directory, changed by the actions; returns its process id or a
// negative errno value. An action that fails ends the new process with status 127.
int process_spawn(const char *path, const char *const argv[], const char *const envp[],
                  const struct pimix_spawn_action *actions, unsigned count, const struct pimix_spawn_attr *attr);
// Makes a child that runs in the caller's memory, as vfork() does, and returns its process id
// once the child has run another program or ended. The child starts as if returning from
// the same system call with 0.
int process_vfork(void);
// Replaces the calling process's program, as execve() does; returns only on failure.
int process_exec(const char *path, const char *const argv[], const char *const envp[]);
// Makes a process the one that inherits the children of processes that end, and that must
// never end itself.
int process_make_init(int pid);
// Ends the calling process with a status made by one of the macros above.
void process_exit(int status) __attribute__((noreturn));
// Waits for a child to end, as waitpid() does; returns its process id, 0 if WNOHANG was given
// and none has ended, or a negative errno value.
int process_wait(int pid, int *status, int options);
// The ticks the calling process has run, and those of its children that have been waited for.
void process_times(struct pimix_tms *tms);
// Moves the end of the calling process's heap, as brk() does; returns the end, which is
// unchanged if addr was refused.
uint32_t process_brk(uint32_t addr);

#if PIMIX_MEASURE
// Reports what the processes there are have used, for when the machine is about to stop, and
// the kernel's tasks.
void process_measure_all(void);
#endif

#endif
