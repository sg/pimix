/* user.ld for objects compiled by tcc without -share-rodata: it addresses constant data
   relative to r9, so .rodata has to be in the data segment. */
ENTRY(_start)

PHDRS
{
    text    PT_LOAD FLAGS(5);
    data    PT_LOAD FLAGS(6);
    dynamic PT_DYNAMIC;
}

SECTIONS
{
    . = 0;

    .text : {
        KEEP(*(.text.start))
        *(.text .text.*)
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
        *(.rodata .rodata.*)
        *(.data .data.*)
        . = ALIGN(4);
        PROVIDE_HIDDEN(__preinit_array_start = .);
        KEEP(*(.preinit_array))
        PROVIDE_HIDDEN(__preinit_array_end = .);
        PROVIDE_HIDDEN(__init_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array))
        PROVIDE_HIDDEN(__init_array_end = .);
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))
        KEEP(*(.fini_array))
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
