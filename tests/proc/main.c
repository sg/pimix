// A firmware that starts the programs under user/ over and over and checks how each ends. A
// line starting with FAIL, or a fault or panic, is a bug.
//
// A character received on UART0 runs a test that needs stack limits and memory protection to
// be enforced, as a board does and picocalc-sim did not always: without them the program
// would damage the kernel. o overflows a program's stack, k writes to kernel memory from a
// program.

#include <errno.h>
#include <string.h>

#include "core/banner.h"
#include "core/fault.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/memmap.h"
#include "core/mpu.h"
#include "core/pmem.h"
#include "core/process.h"
#include "core/signal.h"
#include "core/sched.h"
#include "drivers/uart.h"
#include "fs/bootfs.h"
#include "fs/dev.h"
#include "fs/tmpfs.h"
#include "fs/vfs.h"
#include "hardware/uart.h"

#define PROGRAM(name) extern const uint8_t program_##name##_start[], program_##name##_end[]
PROGRAM(hello);
PROGRAM(args);
PROGRAM(regs);
PROGRAM(heap);
PROGRAM(copy);
PROGRAM(crash);
extern const uint8_t bootfs_start[], bootfs_end[];

#define SPAWN(name, argv, envp) \
    process_spawn_image(#name, program_##name##_start, (size_t)(program_##name##_end - program_##name##_start), argv, envp)

static unsigned failures;

#define CHECK(cond, ...)             \
    do {                             \
        if (!(cond)) {               \
            failures++;              \
            kprintf("FAIL ");        \
            kprintf(__VA_ARGS__);    \
            kprintf("\n");           \
        }                            \
    } while (0)

static const char *const no_env[] = { NULL };

// Waits for one process and returns how it ended, or -1.
static int ended(int pid)
{
    int status = -1;
    int got = process_wait(pid, &status, 0);

    CHECK(got == pid, "waiting for process %d gave %d", pid, got);
    return got == pid ? status : -1;
}

static int crash(const char *what)
{
    const char *const argv[] = { "crash", what, NULL };
    int pid = SPAWN(crash, argv, no_env);

    CHECK(pid > 0, "crash %s did not start: %d", what, pid);
    return pid > 0 ? ended(pid) : -1;
}

// A program stopped by memory protection gets one signal, one stopped because nothing
// answered at the address gets the other, and which it is depends on what enforces it.
static int bad_address(int status)
{
    return status == STATUS_SIGNALED(PIMIX_SIGSEGV) || status == STATUS_SIGNALED(PIMIX_SIGBUS);
}

static void one_pass(void)
{
    const char *const hello_argv[] = { "hello", NULL };
    const char *const args_argv[] = { "args", "one", "", "a longer third argument", NULL };
    const char *const args_env[] = { "HOME=/", "TERM=vt100", NULL };
    const char *const heap_argv[] = { "heap", NULL };
    const char *const copy_argv[] = { "copy", NULL };
    int status, pid;

    pid = SPAWN(hello, hello_argv, no_env);
    CHECK(pid > 0, "hello did not start: %d", pid);
    status = ended(pid);
    CHECK(status == STATUS_EXITED(3), "hello ended with %#x", (unsigned)status);

    pid = SPAWN(args, args_argv, args_env);
    status = ended(pid);
    CHECK(status == STATUS_EXITED(0), "args ended with %#x", (unsigned)status);

    pid = SPAWN(heap, heap_argv, no_env);
    status = ended(pid);
    CHECK(status == STATUS_EXITED(0), "heap ended with %#x", (unsigned)status);

    pid = SPAWN(copy, copy_argv, no_env);
    status = ended(pid);
    CHECK(status == STATUS_EXITED(0), "copy ended with %#x", (unsigned)status);

    // four at once, so that each is switched away from in the middle of its checks
    static const char *const seeds[] = { "1", "2", "3", "4" };
    int regs_pid[4];
    for (unsigned i = 0; i < 4; i++) {
        const char *const argv[] = { "regs", seeds[i], "6", NULL };

        regs_pid[i] = SPAWN(regs, argv, no_env);
        CHECK(regs_pid[i] > 0, "regs %u did not start: %d", i, regs_pid[i]);
    }
    CHECK(process_wait(regs_pid[0], &status, PIMIX_WNOHANG) == 0, "a process that had just started was reported ended");
    for (unsigned i = 0; i < 4; i++) {
        status = ended(regs_pid[i]);
        CHECK(status == STATUS_EXITED(0), "regs %u ended with %#x", i, (unsigned)status);
    }
    CHECK(process_wait(-1, &status, 0) == -ECHILD, "waiting with no children did not fail");

    status = crash("");
    CHECK(status == STATUS_EXITED(99), "crash with nothing to do ended with %#x", (unsigned)status);
    status = crash("write");
    CHECK(bad_address(status), "a write to an address with nothing there ended with %#x", (unsigned)status);
    status = crash("jump");
    CHECK(bad_address(status), "a jump to an address with nothing there ended with %#x", (unsigned)status);
    status = crash("stack-pointer");
    CHECK(bad_address(status), "a system call with a bad stack pointer ended with %#x", (unsigned)status);
    status = crash("undefined");
    CHECK(status == STATUS_SIGNALED(PIMIX_SIGILL), "an undefined instruction ended with %#x", (unsigned)status);
    status = crash("divide");
    CHECK(status == STATUS_SIGNALED(PIMIX_SIGFPE), "a division by zero ended with %#x", (unsigned)status);

    status = crash("kernel-read");
    if (status == STATUS_EXITED(0))
        kprintf("kernel memory is NOT protected from programs (expected in picocalc-sim only)\n");
    else
        CHECK(status == STATUS_SIGNALED(PIMIX_SIGSEGV), "a read of kernel memory ended with %#x", (unsigned)status);

    // files that are not programs, and more arguments than a program may be given
    static const char *const many[3000] = { [0 ... 2998] = "0123456789" };
    pid = process_spawn_image("short", program_hello_start, 40, hello_argv, no_env);
    CHECK(pid == -ENOEXEC, "a file cut short was started: %d", pid);
    pid = process_spawn_image("text", (const uint8_t *)"#!/bin/sh\necho no\n", 18, hello_argv, no_env);
    CHECK(pid == -ENOEXEC, "a file that is not a program was started: %d", pid);
    pid = SPAWN(hello, many, no_env);
    CHECK(pid == -E2BIG, "too many arguments were accepted: %d", pid);

    // programs started from files, which test the file system calls and start others in turn
    static const char *const path_env[] = { "PATH=/bin", NULL };
    static const char *const files_argv[] = { "files", NULL };
    static const char *const spawn_argv[] = { "spawn", NULL };
    pid = process_spawn("/bin/files", files_argv, path_env, NULL, 0, NULL);
    CHECK(pid > 0, "/bin/files did not start: %d", pid);
    status = pid > 0 ? ended(pid) : -1;
    CHECK(status == STATUS_EXITED(0), "files ended with %#x", (unsigned)status);
    pid = process_spawn("/bin/spawn", spawn_argv, path_env, NULL, 0, NULL);
    CHECK(pid > 0, "/bin/spawn did not start: %d", pid);
    status = pid > 0 ? ended(pid) : -1;
    CHECK(status == STATUS_EXITED(0), "spawn ended with %#x", (unsigned)status);
    static const char *const signals_argv[] = { "signals", NULL };
    pid = process_spawn("/bin/signals", signals_argv, path_env, NULL, 0, NULL);
    CHECK(pid > 0, "/bin/signals did not start: %d", pid);
    status = pid > 0 ? ended(pid) : -1;
    CHECK(status == STATUS_EXITED(0), "signals ended with %#x", (unsigned)status);

    static const char *const ids_argv[] = { "ids", NULL };
    pid = process_spawn("/bin/ids", ids_argv, path_env, NULL, 0, NULL);
    CHECK(pid > 0, "/bin/ids did not start: %d", pid);
    process_wait(pid, &status, 0);
    CHECK(status == STATUS_EXITED(0), "ids ended with %#x", (unsigned)status);
    pid = process_spawn("/bin/nothing", hello_argv, no_env, NULL, 0, NULL);
    CHECK(pid == -ENOENT, "a file that is not there was started: %d", pid);
    pid = process_spawn("/bin/hello", many, no_env, NULL, 0, NULL);
    CHECK(pid == -E2BIG, "too many arguments were accepted for a file: %d", pid);
}

static void board_only(int c)
{
    if (c == 'o') {
        int status = crash("overflow");

        CHECK(status == STATUS_SIGNALED(PIMIX_SIGSEGV), "a stack overflow ended with %#x", (unsigned)status);
        kprintf("stack overflow test: status %#x\n", (unsigned)status);
    } else if (c == 'k') {
        int status = crash("kernel-write");

        CHECK(status == STATUS_SIGNALED(PIMIX_SIGSEGV), "a write to kernel memory ended with %#x", (unsigned)status);
        kprintf("kernel write test: status %#x\n", (unsigned)status);
    }
}

// The programs inherit their standard input, output and error from this task, which gives
// them the kernel log for all three.
static void files_init(void)
{
    vfs_init();
    int err = vfs_mount(tmpfs_create(), "/");
    if (!err)
        err = bootfs_unpack(bootfs_start, (size_t)(bootfs_end - bootfs_start));
    if (!err)
        err = dev_init();
    for (int fd = 0; !err && fd < 3; fd++)
        if (vfs_open("/dev/kmsg", PIMIX_O_RDWR, 0) != fd)
            err = -EIO;
    if (err)
        kpanic("the file system could not be set up: %d", err);
}

static void tester(void *arg)
{
    size_t pages = 0, heap = 0;

    (void)arg;
    files_init();
    for (unsigned pass = 1;; pass++) {
        one_pass();
        // let the tasks of the programs that have ended be freed before memory is counted
        ksleep_ms(50);
        if (pass == 1) {
            pages = pmem_free_pages();
            heap = kmem_free();
        }
        CHECK(pmem_free_pages() == pages, "the pool is leaking: %u pages free, %u after the first pass",
              (unsigned)pmem_free_pages(), (unsigned)pages);
        CHECK(kmem_free() + 2 * KSTACK_SIZE >= heap, "the kernel heap is leaking: %u bytes free, %u after the first pass",
              (unsigned)kmem_free(), (unsigned)heap);
        kprintf("proc: pass %u, %u failures\n", pass, failures);

        while (uart_is_readable(uart0))
            board_only(uart_getc(uart0));
    }
}

int main(void)
{
    memmap_init();
    uart_console_init();
    fault_init();
    banner_print("process test ");

    kmem_init();
    pmem_init(pool_base, pool_size);
    sched_init();
    process_init();
    signal_init();
    mpu_init();
    kthread_create("tester", tester, NULL, PRIO_KERNEL, KSTACK_SIZE);
    sched_start();
}
