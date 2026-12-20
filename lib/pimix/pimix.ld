/* How a Pimix program is laid out: text and constants in one segment that needs no changes to
   run at any address, and everything that is written in another, which the kernel copies for
   each process and reaches through r9. */

ENTRY(_start)

/* the C library has versions of these for systems without a kernel, which must not be picked */
EXTERN(sbrk getpid system remove)

PHDRS
{
    text    PT_LOAD FLAGS(5);
    data    PT_LOAD FLAGS(6);
    dynamic PT_DYNAMIC;
    /* its size in memory is what the program asks for beyond its data, for heap and stack */
    stack   PT_GNU_STACK FLAGS(6);
}

SECTIONS
{
    . = 0;

    .text : {
        KEEP(*(.text.start))
        *(.text .text.*)
        *(.rodata .rodata.*)
        . = ALIGN(4);
    } :text

    .ARM.exidx : { *(.ARM.exidx*) } :text
    .ARM.extab : { *(.ARM.extab*) } :text

    .rel.dyn : { *(.rel.dyn) *(.rel.*) } :text
    .dynsym  : { *(.dynsym) } :text
    .dynstr  : { *(.dynstr) } :text
    .hash    : { *(.hash) } :text
    .dynamic : { *(.dynamic) } :text :dynamic

    /* The loader tells addresses of text from addresses of data by their link-time range,
       so the two segments must not be adjacent. */
    . = 0x10000000;

    /* r9 holds the run-time address of this section, which must stay first in the segment */
    .got : {
        *(.got.plt)
        *(.got)
    } :data

    .data : {
        *(.data.rel.ro .data.rel.ro.*)
        *(.data .data.*)
        . = ALIGN(4);
        /* picolibc runs the two lists of what is called before main() as one, from
           __bothinit_array_start to __bothinit_array_end */
        PROVIDE_HIDDEN(__preinit_array_start = .);
        PROVIDE_HIDDEN(__bothinit_array_start = .);
        KEEP(*(.preinit_array))
        PROVIDE_HIDDEN(__preinit_array_end = .);
        PROVIDE_HIDDEN(__init_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array))
        PROVIDE_HIDDEN(__init_array_end = .);
        PROVIDE_HIDDEN(__bothinit_array_end = .);
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))
        KEEP(*(.fini_array))
        /* .fini_array_onexit, where picolibc puts the function that calls what a program
           gave to atexit() */
        KEEP(*(.fini_array*))
        PROVIDE_HIDDEN(__fini_array_end = .);
    } :data

    .bss (NOLOAD) : {
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(4);
    } :data

    /DISCARD/ : {
        *(.interp)
        *(.comment)
        *(.gnu.hash)
        *(.note*)
    }
}
