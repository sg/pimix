# The Raspberry Pi Pico 2 W: RP2350A, 4 MB of flash, no PSRAM.

set(PICO_BOARD pico2_w)
set(PIMIX_IMAGE pimix-pico2w)
set(PIMIX_BOARD_HAS_PSRAM OFF)
set(PIMIX_BOARD_DEFINITIONS)

# What programs that need more than BOARD_ALLOWANCE are given for heap and stack. All of them
# share 272 KB, so each has a limit that a larger board does not set: kilo on the size of a
# file, more on the length of a text, fsck.ext2 on the size of a partition. man does not fit.
set(PIMIX_MEMORY_sh 32K)
set(PIMIX_MEMORY_kilo 64K)
set(PIMIX_MEMORY_fsck.ext2 64K)
set(PIMIX_MEMORY_mkfs.ext2 32K)
set(PIMIX_MEMORY_ld 64K)
set(PIMIX_MEMORY_ar 64K)
set(PIMIX_MEMORY_more 64K)
