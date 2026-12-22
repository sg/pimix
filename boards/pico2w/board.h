#ifndef PIMIX_BOARD_H
#define PIMIX_BOARD_H

// What the kernel has to know of the Raspberry Pi Pico 2 W.

// The pool that programs are given memory from is the top of SRAM, and the kernel's heap ends
// where it begins. Each process takes 20 KB or more of the pool and about 5 KB of the heap, so the
// two are divided to run out at about the same time.
#define BOARD_PSRAM 0
#define BOARD_POOL_PAGES 68u
// Pieces of 4 KB in the block cache. An operation on an ext2 volume can hold four of them while
// it waits for a fifth, and one on a FAT volume two, so with fewer than 11 the volumes of a card
// and the mainboard's PSRAM could hold every piece and wait for each other for ever.
#define BOARD_CACHE_PIECES 12u
// what a program gets for its heap and stack when its file does not say
#define BOARD_ALLOWANCE (16 * 1024)
// Whether the lines that leave the top of a terminal are kept: 128 KB for each is half the pool.
#define BOARD_SCROLLS_BACK 0

#define BOARD_PINS 30
// what is wired to the pins that only this board has: { first, last, owner }
#define BOARD_WIRED

// The header's pin 28 is the converter's channel 2 itself. The supply voltage is on a pin that
// carries the radio's clock, so it is not measured, and the BOOTSEL button is not on any pin.
#define BOARD_ADC_PIN 28

#endif
