// Does one thing that a program must not, chosen by its argument, so that the test can see
// what the kernel makes of it.

#include <stdio.h>
#include <string.h>

void bad_stack_call(void);

static unsigned recurse(unsigned depth)
{
    volatile char pad[256];

    memset((char *)pad, (int)depth, sizeof pad);
    return depth ? recurse(depth - 1) + pad[0] : 0;
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";
    volatile int number = 1000, zero = 0;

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
