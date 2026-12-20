// Checks what the kernel hands a new program, and that system call arguments beyond the
// fourth are found on the stack whatever else the processor has put there.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

long __sys_selftest(long a, long b, long c, long d, long e, long f);
long selftest_odd_stack(long a, long b, long c, long d, long e, long f);

extern char **environ;

static int failures;

#define CHECK(cond)                                           \
    do {                                                      \
        if (!(cond)) {                                        \
            failures++;                                       \
            printf("FAIL args: %s (line %d)\n", #cond, __LINE__); \
        }                                                     \
    } while (0)

int main(int argc, char **argv, char **envp)
{
    volatile float f = 1.5f;

    CHECK(argc == 4);
    CHECK(strcmp(argv[0], "args") == 0);
    CHECK(strcmp(argv[1], "one") == 0);
    CHECK(strcmp(argv[2], "") == 0);
    CHECK(strcmp(argv[3], "a longer third argument") == 0);
    CHECK(argv[4] == NULL);
    CHECK(envp == environ);
    CHECK(envp[0] && strcmp(envp[0], "HOME=/") == 0);
    CHECK(envp[1] && strcmp(envp[1], "TERM=vt100") == 0);
    CHECK(envp[2] == NULL);
    CHECK(getenv("TERM") && strcmp(getenv("TERM"), "vt100") == 0);
    // the stack pointer of a new program is a multiple of 8, as compiled code assumes
    CHECK(((unsigned long)__builtin_frame_address(0) & 3) == 0);

    CHECK(__sys_selftest(1, 2, 3, 4, 5, 6) == 91);
    CHECK(selftest_odd_stack(1, 2, 3, 4, 5, 6) == 91);
    // from here on the processor saves the floating-point registers too at every system call
    f = f * 2;
    CHECK(f == 3.0f);
    CHECK(__sys_selftest(6, 5, 4, 3, 2, 1) == 56);
    CHECK(selftest_odd_stack(6, 5, 4, 3, 2, 1) == 56);
    CHECK(__sys_selftest(0, 0, 0, 0, 0x10000, 0x1000000) == 5 * 0x10000 + 6 * 0x1000000);

    printf("args: %d failures\n", failures);
    return failures != 0;
}
