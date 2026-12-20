// The archive of files the system starts with, as tools/mkbootfs wrote it.

    .section .rodata.bootfs, "a", %progbits
    // programs in it are run where they lie, which needs each to start at a multiple of 16
    .balign 16
    .global bootfs_start
    .global bootfs_end
bootfs_start:
    .incbin "bootfs.img"
bootfs_end:
