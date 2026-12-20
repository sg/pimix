#ifndef PIMIX_CORE_PROCESS_H
#define PIMIX_CORE_PROCESS_H

#include <stddef.h>
#include <stdint.h>

#include "core/list.h"
#include "core/sched.h"
#include "fs/vfs.h"
#include "pimix/abi.h"

#define PROC_NAME_MAX  16
// what a program gets for its heap and stack when its file does not say
#define PROC_ALLOWANCE (64 * 1024)
// the most its argument and environment strings, and the pointers to them, may come to
#define PROC_ARGS_MAX  32768
// brk() leaves at least this much between the heap and the stack pointer
#define PROC_STACK_GAP 1024

// How a process ended, as waitpid() reports it.
#define STATUS_EXITED(code)   (((code) & 0xff) << 8)
#define STATUS_SIGNALED(sig)  ((sig) & 0x7f)

enum proc_state { PROC_ALIVE, PROC_ZOMBIE };

// What the fault handler leaves for the task to report once it is back in thread mode.
struct fault_note {
    uint32_t cfsr;
    uint32_t address;
    uint32_t pc;
    uint8_t exception;
    uint8_t has_address;
};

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
    // one block of PSRAM: data, bss, heap growing up, stack growing down
    uint8_t *block;
    size_t block_size;
    // the text in PSRAM, for a file that could not be run from where it lay
    void *text_copy;
    // the whole executable file in PSRAM, for one whose bytes are not in flash
    void *file_copy;
    // for a process made by vfork() that has not yet run a program of its own: the parent,
    // whose memory it is running in and who sleeps until it has stopped doing so
    struct process *lender;
    struct fs_context fs;
    // the signals the process has asked to have ignored, a bit for each; the processes it
    // starts begin with the same
    uint32_t sig_ignored;
    // ticks run by the children that have been waited for, and their children
    uint32_t child_ticks;
    // ticks run by the process itself, known here once it has ended
    uint32_t ticks;
    uint32_t brk_min;
    uint32_t brk;
    struct fault_note fault;
    char name[PROC_NAME_MAX];
};

void process_init(void);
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
                  const struct pimix_spawn_action *actions, unsigned count);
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

#endif
