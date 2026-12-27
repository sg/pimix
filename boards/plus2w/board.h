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
// The kernel's stack for each process and for most of its own tasks. The most that the test
// suites have used of one is 1240 bytes.
#define BOARD_KSTACK 4096
// how many pages of the pool files are not to take, so that when files in memory have taken the
// rest there is still room for rm
#define BOARD_POOL_KEPT 0u
// what a pipe holds
#define BOARD_PIPE 4096
// how much is kept of what the kernel has said, a power of two
#define BOARD_LOG 8192
// what the network has: packets of 1.5 KB received and not yet read, and bytes to send from
#define BOARD_PACKETS 72
#define BOARD_NET_HEAP (24 * 1024)
// How many full packets a connection may be sent before the sender has to wait for an answer, which takes
// tens of milliseconds to reach a server on the Internet. A program that stops reading keeps this many of
// the packets above, so there have to be enough for several of those.
#define BOARD_WINDOW 12
// how much of the mainboard's PSRAM the kernel keeps from /dev/ram0 for itself
#define BOARD_RAM0_SYSTEM 0u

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
