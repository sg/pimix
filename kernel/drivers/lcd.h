#ifndef PIMIX_DRIVERS_LCD_H
#define PIMIX_DRIVERS_LCD_H

#include <stdint.h>

// The PicoCalc's screen: an ST7365P panel on SPI1's pins that shows 320 lines of the 480 its memory
// holds. Which line of the memory is at the top of the screen can be changed at no cost, so
// a console scrolls by moving that line and drawing only the line that comes into view.
//
// Positions here are on the screen as it is seen, whatever has been scrolled. Nothing is
// locked: the console's task is the only caller.

#define LCD_WIDTH  320
#define LCD_HEIGHT 320

// A colour as the panel takes it: 5 bits of red, 6 of green and 5 of blue.
#define LCD_RGB(r, g, b) ((uint16_t)(((r) >> 3) << 11 | ((g) >> 2) << 5 | ((b) >> 3)))

// Sets the panel up and clears it; must be called from a task, since it sleeps while the
// panel comes out of reset.
void lcd_init(void);
void lcd_fill(unsigned x, unsigned y, unsigned w, unsigned h, uint16_t colour);
// Draws w by h pixels, given row by row.
void lcd_draw(unsigned x, unsigned y, unsigned w, unsigned h, const uint16_t *pixels);
// Moves the picture up by this many lines, or down if negative. The lines that come into
// view hold whatever was last drawn in that part of the memory, so the caller draws them.
void lcd_scroll(int lines);
// Makes the panel ready for a new command when the last may have been cut short, for a
// caller that has interrupted the console's task and will not let it run again.
void lcd_recover(void);
// Puts the picture back where nothing has been scrolled, which leaves it rolled round by as
// many lines as it had been scrolled, for a caller that is about to draw all of it.
void lcd_scroll_reset(void);

#endif
