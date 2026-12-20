// Holds a different value in every register while the kernel switches between processes and
// while it carries out system calls, and counts the registers that come back changed.

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

unsigned regs_spin(unsigned seed, unsigned loops);
unsigned regs_syscall(unsigned seed);

int main(int argc, char **argv)
{
    unsigned seed = argc > 1 ? (unsigned)atoi(argv[1]) * 0x01010101u : 0x12345678u;
    unsigned rounds = argc > 2 ? (unsigned)atoi(argv[2]) : 20;
    unsigned changed = 0;

    for (unsigned i = 0; i < rounds; i++) {
        // long enough that the tick takes the processor away in the middle of most of them
        changed += regs_spin(seed + i, 400000);
        for (unsigned j = 0; j < 50; j++)
            changed += regs_syscall(seed + i * 64 + j);
    }
    printf("regs %s: %u rounds, %u registers changed\n", argc > 1 ? argv[1] : "", rounds, changed);
    return changed != 0;
}
