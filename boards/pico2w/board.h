#ifndef PIMIX_BOARD_H
#define PIMIX_BOARD_H

// What the kernel has to know of the Raspberry Pi Pico 2 W.

// The pool that programs are given memory from is the top of SRAM, and the kernel's heap ends
// where it begins. Each process takes 8 KB or more of the pool and about 3.5 KB of the heap, so
// the two are divided to run out at about the same time.
#define BOARD_PSRAM 0
#define BOARD_POOL_PAGES 76u
// Pieces of 4 KB in the block cache. An operation on an ext2 volume can hold four of them while
// it waits for a fifth, and one on a FAT volume two, so with fewer than 11 the volumes of a card
// and the mainboard's PSRAM could hold every piece and wait for each other for ever.
#define BOARD_CACHE_PIECES 12u
// what a program gets for its heap and stack when its file does not say; those of the system do,
// and are given less (see memory)
#define BOARD_ALLOWANCE (16 * 1024)
// The kernel's stack for each process and for most of its own tasks. The most that the test
// suites have used of one is 1240 bytes, and going past the end stops the system with a message.
#define BOARD_KSTACK 2560
// how many pages of the pool files are not to take, so that when files in memory have taken the
// rest there is still room for rm
#define BOARD_POOL_KEPT 6u
// what a pipe holds, which here is from the kernel's heap
#define BOARD_PIPE 1024
// how much is kept of what the kernel has said, a power of two
#define BOARD_LOG 4096
// what the network has: packets of 1.5 KB received and not yet read, and bytes to send from
#define BOARD_PACKETS 12
#define BOARD_NET_HEAP (14 * 1024)
// how many full packets a connection may be sent before the sender has to wait for an answer
#define BOARD_WINDOW 4
// How much of the mainboard's PSRAM the kernel keeps from /dev/ram0 for what the pool is too small
// for: 512 KB for the lines that leave the top of the terminals, and 200 for what /dev/fb0 shows.
#define BOARD_RAM0_SYSTEM (712u * 1024)

#define BOARD_PINS 30
// what is wired to the pins that only this board has: { first, last, owner }
#define BOARD_WIRED

// The header's pin 28 is the converter's channel 2 itself. The supply voltage is on a pin that
// carries the radio's clock, so it is not measured, and the BOOTSEL button is not on any pin.
#define BOARD_ADC_PIN 28

#endif
