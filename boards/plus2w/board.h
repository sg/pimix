#ifndef PIMIX_BOARD_H
#define PIMIX_BOARD_H

// What the kernel has to know of the Pimoroni Pico Plus 2 W.

// the pool that programs are given memory from is the board's PSRAM
#define BOARD_PSRAM 1
#define BOARD_POOL_PAGES 2048u
// pieces of 4 KB in the block cache
#define BOARD_CACHE_PIECES 128u
// what a program gets for its heap and stack when its file does not say
#define BOARD_ALLOWANCE (64 * 1024)
// whether the lines that leave the top of a terminal are kept
#define BOARD_SCROLLS_BACK 1

#define BOARD_PINS 48
// what is wired to the pins that only this board has: { first, last, owner }
#define BOARD_WIRED { 42, 43, "adc" }, { 45, 45, "boot key" }, { 47, 47, "psram" },

// The header's pin 28 is wired to GPIO42 as well, which is the converter's channel 2; the
// board has a third of its supply voltage on channel 3.
#define BOARD_ADC_PIN 42
#define BOARD_VSYS_PIN 43
// the button marked BOOT
#define BOARD_BUTTON_PIN 45

#endif
