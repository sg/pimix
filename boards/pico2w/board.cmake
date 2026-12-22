# The Raspberry Pi Pico 2 W: RP2350A, 4 MB of flash, no PSRAM.

set(PICO_BOARD pico2_w)
set(PIMIX_IMAGE pimix-pico2w)
set(PIMIX_BOARD_HAS_PSRAM OFF)
set(PIMIX_BOARD_DEFINITIONS)
# the C compiler's 2 MB is more than there is, and these are of no use without it
set(PIMIX_LEFT_OUT ar cc ld)
