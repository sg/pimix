// Does one thing that a program must not, chosen by its argument, so that the test can see
// what the kernel makes of it.

#include <errno.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

void bad_stack_call(void);

static unsigned recurse(unsigned depth)
{
    volatile char pad[256];

    memset((char *)pad, (int)depth, sizeof pad);
    return depth ? recurse(depth - 1) + pad[0] : 0;
}

// Starts this program again to read a number out of this process's memory, which is memory
// like its own but not its own.
static int other(void)
{
    static volatile int secret = 0x5ec2e7;
    char address[20];
    char *arguments[] = { "crash", "peek", address, NULL };
    int status = 0;
    pid_t pid;

    snprintf(address, sizeof address, "%lx", (unsigned long)(uintptr_t)&secret);
    if (posix_spawn(&pid, "/bin/crash", NULL, NULL, arguments, environ) || waitpid(pid, &status, 0) != pid) {
        printf("crash: could not start the reader\n");
        return 1;
    }
    if (WIFSIGNALED(status))
        printf("crash: the reader was ended by signal %d\n", WTERMSIG(status));
    else
        printf("crash: the reader ended with status %d\n", WEXITSTATUS(status));
    return 0;
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";
    volatile int number = 1000, zero = 0;

    if (strcmp(what, "other") == 0)
        return other();
    if (strcmp(what, "peek") == 0 && argc > 2) {
        volatile int *at = (volatile int *)(uintptr_t)strtoul(argv[2], NULL, 16);

        // the kernel will not fetch it for the program either, nor write there
        if (write(1, (const void *)at, sizeof *at) != -1 || errno != EFAULT)
            printf("crash: the kernel read another process's memory\n");
        if (pipe((int *)(uintptr_t)at) != -1 || errno != EFAULT)
            printf("crash: the kernel would write another process's memory\n");
        number = *at;
        printf("crash: read another process's memory: %x\n", (unsigned)number);
        return 0;
    }
    if (strcmp(what, "run-data") == 0) {
        // "bx lr", which returns at once if the processor will run what is on the stack
        uint16_t code[2] = { 0x4770, 0x4770 };

        ((void (*)(void))((uintptr_t)code | 1))();
        printf("crash: ran instructions that were in its data\n");
        return 0;
    }
    if (strcmp(what, "write") == 0) {
        *(volatile int *)0x30000000 = 1;
    } else if (strcmp(what, "undefined") == 0) {
        __asm volatile("udf #1");
    } else if (strcmp(what, "divide") == 0) {
        printf("%d\n", number / zero);
    } else if (strcmp(what, "jump") == 0) {
        ((void (*)(void))0x30000001)();
    } else if (strcmp(what, "stack-pointer") == 0) {
        bad_stack_call();
    } else if (strcmp(what, "kernel-read") == 0) {
        // the kernel's memory starts here; where nothing enforces protection this is harmless
        number = *(volatile int *)0x20000000;
        printf("crash: read kernel memory\n");
        return 0;
    } else if (strcmp(what, "kernel-write") == 0) {
        *(volatile int *)0x20000000 = number;
        printf("crash: wrote kernel memory\n");
        return 0;
    } else if (strcmp(what, "overflow") == 0) {
        // far more than the 64 KB the program has
        printf("%u\n", recurse(4000));
    }
    printf("crash: still running after \"%s\"\n", what);
    return 99;
}
