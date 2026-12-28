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
    program copy
    program crash

    // the archive of files the test starts with, which holds the same programs under /bin
    .section .rodata.bootfs, "a", %progbits
    .balign 16
    .global bootfs_start
    .global bootfs_end
bootfs_start:
    .incbin "bootfs.img"
bootfs_end:
