#ifndef PIMIX_DRIVERS_FONT_H
#define PIMIX_DRIVERS_FONT_H

#include <stdint.h>

// The most a glyph may measure, and the least, which with a screen of 320 pixels each way
// sets the most characters a line and the screen can hold.
#define FONT_MAX_WIDTH  8
#define FONT_MAX_HEIGHT 16
#define FONT_MIN_WIDTH  5
#define FONT_MIN_HEIGHT 8

// Glyphs for the characters from first to first + count - 1, each of height rows of one byte
// whose bit 7 is the leftmost pixel.
struct font {
    uint8_t width;
    uint8_t height;
    uint8_t first;
    uint16_t count;
    const uint8_t *rows;
};

extern const struct font font_default;

#endif
