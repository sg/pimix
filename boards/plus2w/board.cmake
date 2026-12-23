# The Pimoroni Pico Plus 2 W: RP2350B, 16 MB of flash, 8 MB of PSRAM.

set(PICO_BOARD pimoroni_pico_plus2_w_rp2350)
set(PIMIX_IMAGE pimix-pim2w)
# the trial firmware under trials/ measures and uses the PSRAM
set(PIMIX_BOARD_HAS_PSRAM ON)
# reading the chip's ID avoids the SDK's fixed-size start-up path, which can hard fault
# after a warm reset (pico-sdk issue 3335)
set(PIMIX_BOARD_DEFINITIONS PICO_AUTO_DETECT_PSRAM_SIZE=1)
# every program is in the system's files
set(PIMIX_LEFT_OUT)
