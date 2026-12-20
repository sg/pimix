    .macro program name
    .section .rodata.program_\name, "a", %progbits
    @ matches the alignment the programs' segments are linked with, so their text can run
    @ where it lies
    .balign 16
    .global program_\name\()_start
    .global program_\name\()_end
program_\name\()_start:
    .incbin "probe_\name\().elf"
program_\name\()_end:
    .endm

    program O0
    program O2
    program Os
    program libc_O2
    program libc_Os
#ifdef TRIAL_TCC
    program tcc
#endif
