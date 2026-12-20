// The test programs, each an executable file as tools/pimix-cc wrote it.

    .macro program name
    .section .rodata.program_\name, "a", %progbits
    // programs are linked so that their text can run at any address that is a multiple of 16
    .balign 16
    .global program_\name\()_start
    .global program_\name\()_end
program_\name\()_start:
    .incbin "\name"
program_\name\()_end:
    .endm

    program hello
    program args
    program regs
    program heap
    program crash
