# The Pimoroni Pico Plus 2 W: RP2350B, 16 MB of flash, 8 MB of PSRAM.

set(PICO_BOARD pimoroni_pico_plus2_w_rp2350)
set(PIMIX_IMAGE pimix)
# the trial firmware under trials/ measures and uses the PSRAM
set(PIMIX_BOARD_HAS_PSRAM ON)
# reading the chip's ID avoids the SDK's fixed-size start-up path, which can hard fault
# after a warm reset (pico-sdk issue 3335)
set(PIMIX_BOARD_DEFINITIONS PICO_AUTO_DETECT_PSRAM_SIZE=1)

# What programs that need more than BOARD_ALLOWANCE are given for heap and stack: the shell
# needs room for the commands it has read and the depth to which they nest; kilo holds the whole
# of the file being edited; fsck.ext2 keeps a bit for every block and a byte for every inode,
# which comes to 2 MB for a file system of 40 GB; mkfs.ext2 keeps 32 bytes for every group of
# blocks; ld keeps every object file it links and the index of every library, ar the whole of an
# archive, more the whole of the text it shows, so that it can go back through it, and man a
# page's tables and macros, and the files and macros it is reading within each other.
set(PIMIX_MEMORY_sh 128K)
set(PIMIX_MEMORY_kilo 1M)
set(PIMIX_MEMORY_fsck.ext2 2M)
set(PIMIX_MEMORY_mkfs.ext2 128K)
set(PIMIX_MEMORY_ld 1M)
set(PIMIX_MEMORY_ar 1M)
set(PIMIX_MEMORY_more 512K)
set(PIMIX_MEMORY_man 256K)
