// The PicoCalc's screen as four terminals. One task draws everything: it takes what programs
// have written to each terminal, keeps what each shows as a grid of characters, and draws the
// grid of the terminal that is on the screen. Nothing but that task touches the grids or the
// panel, so neither needs a lock.

#include "tty/vt.h"

#include <errno.h>
#include <string.h>

#include "core/arch.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/sched.h"
#include "core/uaccess.h"
#include "drivers/font.h"
#include "drivers/lcd.h"
#include "fs/poll.h"
#include "tty/rows.h"

#define MAX_COLS (LCD_WIDTH / FONT_MIN_WIDTH)
#define MAX_ROWS (LCD_HEIGHT / FONT_MIN_HEIGHT)
#define OUT_SIZE 512
#define PARAMS   8
// half a second of cursor, half a second without
#define BLINK    (HZ / 2)

// What one place on a terminal shows: a glyph of the font, with the foreground colour in
// bits 0-3 of attr, the background in bits 4-6 and underlining in bit 7.
struct cell {
    uint8_t glyph;
    uint8_t attr;
};

#define UNDERLINE 0x80

enum { NORMAL, ESCAPE, CSI, OSC, OSC_ESCAPE, CHARSET };

// what a cursor position saved by a program holds
struct saved {
    uint8_t x, y, fg, bg, bold, underline, reverse, graphics[2], shifted;
};

struct vt {
    struct tty tty;
    // MAX_ROWS rows of MAX_COLS, of which the font in use fills the first rows of the first
    // columns; NULL until the terminal is first used
    struct cell *cells;
    // The rows that have left the top are kept in ROWS_KEPT places (tty/rows.h), used in turn: the
    // one that is next, and how many hold a row.
    uint16_t kept_next;
    volatile uint16_t kept_count;
    // How many rows above the bottom the screen shows the terminal from, and how many the keys
    // have asked for. The first is the task's alone; interrupts are off while the second changes.
    uint16_t back;
    volatile uint16_t back_wanted;
    // what the screen shows of a terminal that is scrolled back has to be drawn again
    uint8_t stale;
    // what programs have written and the console task has yet to act on, oldest at head
    uint8_t out[OUT_SIZE];
    uint16_t out_head, out_count;
    // set while the task is acting on bytes it has taken from out
    uint8_t working;

    uint8_t x, y;
    // the rows that scroll, first and last
    uint8_t top, bottom;
    uint8_t fg, bg, bold, underline, reverse;
    // the cursor is past the last column, and the next character starts a new line
    uint8_t wrap_next;
    uint8_t autowrap, origin, insert, cursor_on, application_keys;
    // for each of the two character sets a program can choose between, whether it is the
    // line-drawing one, and which of the two is in use
    uint8_t graphics[2], shifted;
    struct saved saved;

    uint8_t state;
    uint8_t private;
    uint8_t nparam;
    uint16_t param[PARAMS];
    // the code of a UTF-8 character that is still arriving, and how many bytes are to come
    uint32_t code;
    uint8_t code_first, code_left;
};

static struct vt vts[VT_COUNT];
// the terminal on the screen, and the one asked for with vt_switch()
static struct vt *seen = &vts[0];
static volatile uint8_t wanted;

// The font of every terminal, and the number of characters it puts across and down the screen.
static struct font font;
static unsigned cols, rows;
// a font a program has given, for the task to take up, and what became of it
static struct font new_font;
static volatile uint8_t font_waiting;
static struct waitq font_wait = WAITQ_INIT(font_wait);
static struct mutex font_lock = MUTEX_INIT(font_lock);

// the brightest white, since the usual grey is hard to read on the PicoCalc's panel
#define DEFAULT_FG 15
#define DEFAULT_BG 0
// white has no brighter shade to show bold with
#define BOLD_FG    14
// stands for the text's colour, apart from the sixteen so that white a program asks for stays white
#define NO_FG      16

// The colours of text without one of its own on every terminal, and those a program has given
// for the task to take up.
static struct pimix_vt_colours colours = { DEFAULT_FG, BOLD_FG }, new_colours = { DEFAULT_FG, BOLD_FG };
static volatile uint8_t colours_waiting;

// What the frame buffer's device asks of the task: to take the screen from the terminals or
// give it back, or to draw rows of pixels. While it has the screen, terminals go on taking
// what is written to them and draw none of it.
enum { ASK_NOTHING, ASK_TAKE, ASK_GIVE, ASK_DRAW };
static struct {
    volatile uint8_t what;
    unsigned y, rows;
    const uint16_t *pixels;
} asked;
static uint8_t pictures;
static struct waitq asked_wait = WAITQ_INIT(asked_wait);
static struct mutex asked_lock = MUTEX_INIT(asked_lock);

static struct waitq wake = WAITQ_INIT(wake);
// set once the task has the panel and the first terminal ready, and when the machine is
// stopping and the task will not run again
static uint8_t ready, stopping;
static volatile uint8_t log_waiting, blink_waiting;
static uint32_t log_pos;
static struct ktimer blink_timer;
// whether the cursor is drawn at the moment, and whether it should be at this point of its
// blinking
static uint8_t cursor_drawn, blink_on = 1;

static const uint16_t palette[16] = {
    LCD_RGB(0, 0, 0),       LCD_RGB(170, 0, 0),    LCD_RGB(0, 170, 0),    LCD_RGB(170, 85, 0),
    LCD_RGB(0, 0, 170),     LCD_RGB(170, 0, 170),  LCD_RGB(0, 170, 170),  LCD_RGB(170, 170, 170),
    LCD_RGB(85, 85, 85),    LCD_RGB(255, 85, 85),  LCD_RGB(85, 255, 85),  LCD_RGB(255, 255, 85),
    LCD_RGB(85, 85, 255),   LCD_RGB(255, 85, 255), LCD_RGB(85, 255, 255), LCD_RGB(255, 255, 255),
};

static struct cell *cell_at(struct vt *vt, unsigned y, unsigned x)
{
    return &vt->cells[y * MAX_COLS + x];
}

// The attributes new characters are written with.
static uint8_t attr_now(const struct vt *vt)
{
    unsigned fg = vt->fg | (vt->bold ? 8 : 0), bg = vt->bg;

    if (vt->fg == NO_FG)
        fg = vt->bold ? colours.bold : colours.text;

    if (vt->reverse) {
        unsigned t = fg;

        fg = bg;
        bg = t & 7;
    }
    return (uint8_t)(fg | bg << 4 | (vt->underline ? UNDERLINE : 0));
}

// What erasing leaves: a space in the colours in use.
static struct cell blank(const struct vt *vt)
{
    return (struct cell){ ' ', (uint8_t)(attr_now(vt) & ~UNDERLINE) };
}

_Static_assert(ROWS_BYTES == MAX_COLS * sizeof(struct cell), "a row that is kept is not a row of cells");

// The cells that a row of the screen shows, which are kept ones for the first `back` rows. They
// are good until the next call.
static const struct cell *shown_row(struct vt *vt, unsigned row)
{
    static struct cell buffer[MAX_COLS];

    if (row >= vt->back)
        return cell_at(vt, row - vt->back, 0);

    const struct cell *kept = rows_get((unsigned)(vt - vts), (vt->kept_next + ROWS_KEPT - (vt->back - row)) % ROWS_KEPT, buffer);

    if (!kept) {
        for (unsigned x = 0; x < MAX_COLS; x++)
            buffer[x] = (struct cell){ ' ', DEFAULT_FG };
        kept = buffer;
    }
    return kept;
}

// Draws a cell at a place on the screen.
static void draw_glyph(unsigned row, unsigned x, struct cell c, int as_cursor)
{
    uint16_t pixels[FONT_MAX_WIDTH * FONT_MAX_HEIGHT];
    uint16_t fg = palette[c.attr & 15], bg = palette[(c.attr >> 4) & 7];
    unsigned glyph = c.glyph - font.first;

    // a character the font has no glyph for is shown as its first
    if (c.glyph < font.first || glyph >= font.count)
        glyph = 0;
    if (as_cursor) {
        uint16_t t = fg;

        fg = bg;
        bg = t;
    }

    const uint8_t *bits = font.rows + glyph * font.height;
    uint16_t *p = pixels;

    for (unsigned r = 0; r < font.height; r++) {
        unsigned row = (c.attr & UNDERLINE) && r == font.height - 1u ? 0xff : bits[r];

        for (unsigned i = 0; i < font.width; i++)
            *p++ = (row & (0x80 >> i)) ? fg : bg;
    }
    lcd_draw(x * font.width, row * font.height, font.width, font.height, pixels);
}

// Draws one of a terminal's cells, unless scrolling back has put it below the screen.
static void draw_cell(struct vt *vt, unsigned y, unsigned x, int as_cursor)
{
    if (y + vt->back < rows)
        draw_glyph(y + vt->back, x, *cell_at(vt, y, x), as_cursor);
}

// Whether what is written to a terminal is to be drawn as well as remembered.
static int on_screen(const struct vt *vt)
{
    return vt == seen && !pictures;
}

static void cursor_hide(void)
{
    if (cursor_drawn) {
        draw_cell(seen, seen->y, seen->x, 0);
        cursor_drawn = 0;
    }
}

static void cursor_show(void)
{
    if (!cursor_drawn && !pictures && seen->cursor_on && blink_on && seen->cells && !seen->back) {
        draw_cell(seen, seen->y, seen->x, 1);
        cursor_drawn = 1;
    }
}

static void set_cell(struct vt *vt, unsigned y, unsigned x, struct cell c)
{
    struct cell *at = cell_at(vt, y, x);

    // most of what a program that redraws its whole screen writes is already there
    if (at->glyph == c.glyph && at->attr == c.attr)
        return;
    *at = c;
    if (on_screen(vt))
        draw_cell(vt, y, x, 0);
}

// Erases columns x0 up to x1 of a row.
static void erase(struct vt *vt, unsigned y, unsigned x0, unsigned x1)
{
    struct cell b = blank(vt);
    int changed = 0;

    for (unsigned x = x0; x < x1; x++) {
        struct cell *at = cell_at(vt, y, x);

        if (at->glyph != b.glyph || at->attr != b.attr) {
            *at = b;
            changed = 1;
        }
    }
    y += vt->back;
    if (changed && on_screen(vt) && y < rows)
        lcd_fill(x0 * font.width, y * font.height, (x1 - x0) * font.width, font.height, palette[(b.attr >> 4) & 7]);
}

// Draws the whole of a terminal, whatever the panel shows now.
static void redraw(struct vt *vt)
{
    if (pictures)
        return;
    lcd_scroll_reset();
    lcd_fill(0, 0, LCD_WIDTH, LCD_HEIGHT, palette[DEFAULT_BG]);
    for (unsigned y = 0; y < rows; y++) {
        const struct cell *row = shown_row(vt, y);

        for (unsigned x = 0; x < cols; x++)
            if (row[x].glyph != ' ' || (row[x].attr & 0xf0))
                draw_glyph(y, x, row[x], 0);
    }
    cursor_drawn = 0;
    vt->stale = 0;
}

// Fills the rows that scrolling the panel has brought into view, and what the panel shows
// beside and below the characters, which scrolling moves as well.
static void fill_exposed(struct vt *vt, unsigned first, unsigned count)
{
    unsigned width = cols * font.width, height = rows * font.height;

    lcd_fill(0, first * font.height, width, count * font.height, palette[(blank(vt).attr >> 4) & 7]);
    lcd_fill(width, first * font.height, LCD_WIDTH - width, count * font.height, palette[DEFAULT_BG]);
    lcd_fill(0, height, LCD_WIDTH, LCD_HEIGHT - height, palette[DEFAULT_BG]);
}

// Drops the rows that could be scrolled back to, and shows the bottom.
static void forget_kept(struct vt *vt)
{
    uint32_t state = irq_save();

    vt->stale |= vt->back != 0;
    vt->kept_count = vt->back = vt->back_wanted = 0;
    irq_restore(state);
}

// Keeps the first n rows, which are about to leave the top. A screen that is scrolled back
// goes on showing the same lines, which are then further from the bottom; returns 0 if it
// cannot, because the oldest of them had to make room.
static int keep_rows(struct vt *vt, unsigned n)
{
    unsigned number = (unsigned)(vt - vts);
    int err = 0;

    // when the machine is stopping this may not be the task, which alone may allocate
    if (stopping)
        return 0;
    for (unsigned y = 0; y < n && !err; y++) {
        err = rows_ready(number) ? rows_put(number, vt->kept_next, cell_at(vt, y, 0)) : -EIO;
        vt->kept_next = (uint16_t)((vt->kept_next + 1) % ROWS_KEPT);
    }
    if (err) {
        // those kept before would seem to be followed by whatever is kept next
        forget_kept(vt);
        return 0;
    }

    uint32_t state = irq_save();
    unsigned count = vt->kept_count + n, back = vt->back ? vt->back + n : 0;
    unsigned back_wanted = vt->back_wanted ? vt->back_wanted + n : 0;

    if (count > ROWS_KEPT)
        count = ROWS_KEPT;
    vt->kept_count = (uint16_t)count;
    vt->back = (uint16_t)(back < count ? back : count);
    vt->back_wanted = (uint16_t)(back_wanted < count ? back_wanted : count);
    irq_restore(state);
    return back <= count;
}

// Moves rows first + n to last up to first, and erases the n rows that leaves at the bottom.
// With `keep`, rows that leave the top of the screen can be scrolled back to.
static void scroll_up(struct vt *vt, unsigned first, unsigned last, unsigned n, int keep)
{
    struct cell b = blank(vt);

    if (n > last - first + 1)
        n = last - first + 1;
    if (!n)
        return;
    if (first == 0 && last == rows - 1) {
        int same = keep && keep_rows(vt, n);

        memmove(cell_at(vt, 0, 0), cell_at(vt, n, 0), (rows - n) * MAX_COLS * sizeof(struct cell));
        for (unsigned y = rows - n; y < rows; y++)
            for (unsigned x = 0; x < cols; x++)
                *cell_at(vt, y, x) = b;
        if (vt->back)
            vt->stale |= !same;
        if (vt->back || !on_screen(vt))
            return;
        // the panel moves its picture, and only the new rows are drawn
        lcd_scroll((int)(n * font.height));
        fill_exposed(vt, rows - n, n);
        return;
    }
    for (unsigned y = first; y + n <= last; y++)
        for (unsigned x = 0; x < cols; x++)
            set_cell(vt, y, x, *cell_at(vt, y + n, x));
    for (unsigned y = last - n + 1; y <= last; y++)
        erase(vt, y, 0, cols);
}

static void scroll_down(struct vt *vt, unsigned first, unsigned last, unsigned n)
{
    struct cell b = blank(vt);

    if (n > last - first + 1)
        n = last - first + 1;
    if (!n)
        return;
    if (first == 0 && last == rows - 1) {
        memmove(cell_at(vt, n, 0), cell_at(vt, 0, 0), (rows - n) * MAX_COLS * sizeof(struct cell));
        for (unsigned y = 0; y < n; y++)
            for (unsigned x = 0; x < cols; x++)
                *cell_at(vt, y, x) = b;
        if (vt->back)
            vt->stale = 1;
        if (vt->back || !on_screen(vt))
            return;
        lcd_scroll(-(int)(n * font.height));
        fill_exposed(vt, 0, n);
        return;
    }
    for (unsigned y = last; y >= first + n; y--)
        for (unsigned x = 0; x < cols; x++)
            set_cell(vt, y, x, *cell_at(vt, y - n, x));
    for (unsigned y = first; y < first + n; y++)
        erase(vt, y, 0, cols);
}

static void line_feed(struct vt *vt)
{
    if (vt->y == vt->bottom)
        scroll_up(vt, vt->top, vt->bottom, 1, 1);
    else if (vt->y < rows - 1)
        vt->y++;
}

static void reverse_line_feed(struct vt *vt)
{
    if (vt->y == vt->top)
        scroll_down(vt, vt->top, vt->bottom, 1);
    else if (vt->y > 0)
        vt->y--;
}

static void move_to(struct vt *vt, int y, int x)
{
    int first = vt->origin ? vt->top : 0, last = vt->origin ? vt->bottom : (int)rows - 1;

    if (vt->origin)
        y += first;
    vt->y = (uint8_t)(y < first ? first : y > last ? last : y);
    vt->x = (uint8_t)(x < 0 ? 0 : x >= (int)cols ? (int)cols - 1 : x);
    vt->wrap_next = 0;
}

static void save_cursor(struct vt *vt)
{
    vt->saved = (struct saved){ vt->x, vt->y, vt->fg, vt->bg, vt->bold, vt->underline, vt->reverse,
                                { vt->graphics[0], vt->graphics[1] }, vt->shifted };
}

static void restore_cursor(struct vt *vt)
{
    const struct saved *s = &vt->saved;

    vt->x = s->x < cols ? s->x : (uint8_t)(cols - 1);
    vt->y = s->y < rows ? s->y : (uint8_t)(rows - 1);
    vt->fg = s->fg;
    vt->bg = s->bg;
    vt->bold = s->bold;
    vt->underline = s->underline;
    vt->reverse = s->reverse;
    vt->graphics[0] = s->graphics[0];
    vt->graphics[1] = s->graphics[1];
    vt->shifted = s->shifted;
    vt->wrap_next = 0;
}

// Everything as it is when the terminal is first used, the screen cleared.
static void reset(struct vt *vt)
{
    forget_kept(vt);
    vt->x = vt->y = 0;
    vt->top = 0;
    vt->bottom = (uint8_t)(rows - 1);
    vt->fg = NO_FG;
    vt->bg = DEFAULT_BG;
    vt->bold = vt->underline = vt->reverse = 0;
    vt->wrap_next = vt->origin = vt->insert = vt->application_keys = 0;
    vt->autowrap = vt->cursor_on = 1;
    vt->graphics[0] = vt->graphics[1] = vt->shifted = 0;
    vt->state = NORMAL;
    vt->code_left = 0;
    save_cursor(vt);
    for (unsigned y = 0; y < MAX_ROWS; y++)
        for (unsigned x = 0; x < MAX_COLS; x++)
            *cell_at(vt, y, x) = blank(vt);
    if (vt == seen)
        redraw(vt);
}

// The glyph for one of the line-drawing characters, given as the letter that stands for it
// in the VT100's second character set. The font the system starts with has them where code
// page 437 does; nothing is known of how another font is laid out, so with one of those they
// are made of ordinary characters.
static uint8_t line_glyph(uint8_t c)
{
    static const struct {
        uint8_t letter, glyph, plain;
    } map[] = {
        { 'j', 0xd9, '+' }, { 'k', 0xbf, '+' }, { 'l', 0xda, '+' }, { 'm', 0xc0, '+' }, { 'n', 0xc5, '+' },
        { 'q', 0xc4, '-' }, { 't', 0xc3, '+' }, { 'u', 0xb4, '+' }, { 'v', 0xc1, '+' }, { 'w', 0xc2, '+' },
        { 'x', 0xb3, '|' }, { 'a', 0xb1, '#' }, { '`', 0x04, '*' }, { 'o', 0xc4, '-' }, { 'p', 0xc4, '-' },
        { 'r', 0xc4, '-' }, { 's', '_', '_' },  { 'f', 0xf8, 'o' }, { 'g', 0xf1, '+' }, { 'y', 0xf3, '<' },
        { 'z', 0xf2, '>' }, { '~', 0xfa, '.' },
    };

    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (map[i].letter == c)
            return font.rows == font_default.rows ? map[i].glyph : map[i].plain;
    return c;
}

// The glyph for a character that UTF-8 spells with more than one byte.
static uint8_t wide_glyph(uint32_t code)
{
    static const struct {
        uint16_t code;
        uint8_t letter;
    } lines[] = {
        { 0x2500, 'q' }, { 0x2502, 'x' }, { 0x250c, 'l' }, { 0x2510, 'k' }, { 0x2514, 'm' }, { 0x2518, 'j' },
        { 0x251c, 't' }, { 0x2524, 'u' }, { 0x252c, 'w' }, { 0x2534, 'v' }, { 0x253c, 'n' }, { 0x2592, 'a' },
        { 0x25c6, '`' },
    };

    // as on the Linux console, these 256 codes are the font's glyphs by their numbers
    if (code >= 0xf000 && code <= 0xf0ff)
        return (uint8_t)code;
    for (size_t i = 0; i < sizeof lines / sizeof lines[0]; i++)
        if (lines[i].code == code)
            return line_glyph(lines[i].letter);
    return '?';
}

static void put_glyph(struct vt *vt, uint8_t glyph)
{
    if (vt->wrap_next) {
        vt->wrap_next = 0;
        vt->x = 0;
        line_feed(vt);
    }
    if (vt->insert)
        for (unsigned x = cols - 1; x > vt->x; x--)
            set_cell(vt, vt->y, x, *cell_at(vt, vt->y, x - 1));
    set_cell(vt, vt->y, vt->x, (struct cell){ glyph, attr_now(vt) });
    if (vt->x < cols - 1)
        vt->x++;
    else
        vt->wrap_next = vt->autowrap;
}

// Answers a program's question as if the answer had been typed.
static void reply(struct vt *vt, const char *text)
{
    while (*text)
        tty_input(&vt->tty, (uint8_t)*text++);
}

static void reply_number(char **p, unsigned n)
{
    char digits[5];
    int i = 0;

    do {
        digits[i++] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    while (i)
        *(*p)++ = digits[--i];
}

// The colour among the sixteen that is nearest to one given as red, green and blue.
static unsigned nearest(unsigned r, unsigned g, unsigned b)
{
    unsigned bright = (r > 200 || g > 200 || b > 200) ? 8 : 0;
    unsigned level = bright ? 128 : 64;

    return (r >= level ? 1 : 0) | (g >= level ? 2 : 0) | (b >= level ? 4 : 0) | bright;
}

// One of the 256 colours of xterm as one of the sixteen.
static unsigned from_256(unsigned n)
{
    if (n < 16)
        return n;
    if (n >= 232) {
        unsigned level = 8 + (n - 232) * 10;

        return nearest(level, level, level);
    }
    n -= 16;
    return nearest(n / 36 * 51, n / 6 % 6 * 51, n % 6 * 51);
}

static void set_attributes(struct vt *vt)
{
    for (unsigned i = 0; i < vt->nparam; i++) {
        unsigned p = vt->param[i];

        if (p == 0) {
            vt->fg = NO_FG;
            vt->bg = DEFAULT_BG;
            vt->bold = vt->underline = vt->reverse = 0;
        } else if (p == 1) {
            vt->bold = 1;
        } else if (p == 4) {
            vt->underline = 1;
        } else if (p == 7) {
            vt->reverse = 1;
        } else if (p == 22) {
            vt->bold = 0;
        } else if (p == 24) {
            vt->underline = 0;
        } else if (p == 27) {
            vt->reverse = 0;
        } else if (p >= 30 && p <= 37) {
            vt->fg = (uint8_t)(p - 30);
        } else if (p == 39) {
            vt->fg = NO_FG;
        } else if (p >= 40 && p <= 47) {
            vt->bg = (uint8_t)(p - 40);
        } else if (p == 49) {
            vt->bg = DEFAULT_BG;
        } else if (p >= 90 && p <= 97) {
            vt->fg = (uint8_t)(p - 90 + 8);
        } else if (p >= 100 && p <= 107) {
            vt->bg = (uint8_t)(p - 100);
        } else if (p == 38 || p == 48) {
            // a colour by its number among 256, or as red, green and blue
            unsigned colour;

            if (i + 2 < vt->nparam && vt->param[i + 1] == 5) {
                colour = from_256(vt->param[i + 2]);
                i += 2;
            } else if (i + 4 < vt->nparam && vt->param[i + 1] == 2) {
                colour = nearest(vt->param[i + 2], vt->param[i + 3], vt->param[i + 4]);
                i += 4;
            } else {
                break;
            }
            if (p == 38)
                vt->fg = (uint8_t)colour;
            else
                vt->bg = (uint8_t)(colour & 7);
        }
    }
}

static void set_mode(struct vt *vt, int on)
{
    for (unsigned i = 0; i < vt->nparam; i++) {
        unsigned p = vt->param[i];

        if (!vt->private) {
            if (p == 4)
                vt->insert = (uint8_t)on;
            continue;
        }
        if (p == 1) {
            vt->application_keys = (uint8_t)on;
        } else if (p == 6) {
            vt->origin = (uint8_t)on;
            move_to(vt, 0, 0);
        } else if (p == 7) {
            vt->autowrap = (uint8_t)on;
        } else if (p == 25) {
            vt->cursor_on = (uint8_t)on;
        } else if (p == 47 || p == 1047 || p == 1049) {
            // There is no second screen to change to. Clearing this one is what a program
            // that asks for the other expects to find there and to leave behind.
            for (unsigned y = 0; y < rows; y++)
                erase(vt, y, 0, cols);
            move_to(vt, 0, 0);
        }
    }
}

static void csi(struct vt *vt, uint8_t final)
{
    unsigned first = vt->param[0], second = vt->nparam > 1 ? vt->param[1] : 0;
    // most take a count, of which none given means one
    unsigned n = first ? first : 1;

    switch (final) {
    case 'A': move_to(vt, (int)vt->y - (int)n - (vt->origin ? vt->top : 0), vt->x); break;
    case 'B':
    case 'e': move_to(vt, (int)(vt->y + n) - (vt->origin ? vt->top : 0), vt->x); break;
    case 'C':
    case 'a': move_to(vt, vt->y - (vt->origin ? vt->top : 0), (int)(vt->x + n)); break;
    case 'D': move_to(vt, vt->y - (vt->origin ? vt->top : 0), (int)vt->x - (int)n); break;
    case 'E': move_to(vt, (int)(vt->y + n) - (vt->origin ? vt->top : 0), 0); break;
    case 'F': move_to(vt, (int)vt->y - (int)n - (vt->origin ? vt->top : 0), 0); break;
    case 'G':
    case '`': move_to(vt, vt->y - (vt->origin ? vt->top : 0), (int)n - 1); break;
    case 'd': move_to(vt, (int)n - 1, vt->x); break;
    case 'H':
    case 'f': move_to(vt, (int)n - 1, (int)(second ? second : 1) - 1); break;
    case 'J':
        if (first == 0) {
            erase(vt, vt->y, vt->x, cols);
            for (unsigned y = vt->y + 1u; y < rows; y++)
                erase(vt, y, 0, cols);
        } else if (first == 1) {
            for (unsigned y = 0; y < vt->y; y++)
                erase(vt, y, 0, cols);
            erase(vt, vt->y, 0, vt->x + 1u);
        } else {
            // 3 is the Linux console's, and takes what has been scrolled off as well
            if (first == 3)
                forget_kept(vt);
            for (unsigned y = 0; y < rows; y++)
                erase(vt, y, 0, cols);
        }
        break;
    case 'K':
        if (first == 0)
            erase(vt, vt->y, vt->x, cols);
        else if (first == 1)
            erase(vt, vt->y, 0, vt->x + 1u);
        else
            erase(vt, vt->y, 0, cols);
        break;
    case 'L':
        if (vt->y >= vt->top && vt->y <= vt->bottom)
            scroll_down(vt, vt->y, vt->bottom, n);
        break;
    case 'M':
        if (vt->y >= vt->top && vt->y <= vt->bottom)
            scroll_up(vt, vt->y, vt->bottom, n, 0);
        break;
    case 'P':
        if (n > cols - vt->x)
            n = cols - vt->x;
        for (unsigned x = vt->x; x + n < cols; x++)
            set_cell(vt, vt->y, x, *cell_at(vt, vt->y, x + n));
        erase(vt, vt->y, cols - n, cols);
        break;
    case '@':
        if (n > cols - vt->x)
            n = cols - vt->x;
        for (unsigned x = cols - 1; x >= vt->x + n; x--)
            set_cell(vt, vt->y, x, *cell_at(vt, vt->y, x - n));
        erase(vt, vt->y, vt->x, vt->x + n);
        break;
    case 'X':
        erase(vt, vt->y, vt->x, vt->x + n < cols ? vt->x + n : cols);
        break;
    case 'S': scroll_up(vt, vt->top, vt->bottom, n, 1); break;
    case 'T': scroll_down(vt, vt->top, vt->bottom, n); break;
    case 'm':
        if (!vt->private)
            set_attributes(vt);
        break;
    case 'h': set_mode(vt, 1); break;
    case 'l': set_mode(vt, 0); break;
    case 'r': {
        unsigned top = n, bottom = second ? second : rows;

        if (bottom > rows)
            bottom = rows;
        if (top < bottom) {
            vt->top = (uint8_t)(top - 1);
            vt->bottom = (uint8_t)(bottom - 1);
            move_to(vt, 0, 0);
        }
        break;
    }
    case 's': save_cursor(vt); break;
    case 'u': restore_cursor(vt); break;
    case 'n':
        if (first == 5) {
            reply(vt, "\033[0n");
        } else if (first == 6) {
            char text[16], *p = text;

            *p++ = '\033';
            *p++ = '[';
            reply_number(&p, vt->y + 1u - (vt->origin ? vt->top : 0u));
            *p++ = ';';
            reply_number(&p, vt->x + 1u);
            *p++ = 'R';
            *p = 0;
            reply(vt, text);
        }
        break;
    case 'c':
        // what a VT102 says it is
        if (!vt->private)
            reply(vt, "\033[?6c");
        break;
    default:
        break;
    }
}

static void control(struct vt *vt, uint8_t c)
{
    switch (c) {
    case '\b':
        if (vt->x > 0)
            vt->x--;
        vt->wrap_next = 0;
        break;
    case '\t':
        vt->x = (uint8_t)((vt->x | 7) + 1u < cols ? (vt->x | 7) + 1u : cols - 1);
        break;
    case '\n':
    case '\v':
    case '\f':
        vt->wrap_next = 0;
        line_feed(vt);
        break;
    case '\r':
        vt->x = 0;
        vt->wrap_next = 0;
        break;
    case 0x0e: vt->shifted = 1; break;
    case 0x0f: vt->shifted = 0; break;
    case 0x1b: vt->state = ESCAPE; break;
    default: break;
    }
}

static void escape(struct vt *vt, uint8_t c)
{
    vt->state = NORMAL;
    switch (c) {
    case '[':
        vt->state = CSI;
        vt->private = 0;
        vt->nparam = 0;
        memset(vt->param, 0, sizeof vt->param);
        break;
    case ']': vt->state = OSC; break;
    case '(':
    case ')':
        vt->state = CHARSET;
        vt->private = c == ')';
        break;
    case '7': save_cursor(vt); break;
    case '8': restore_cursor(vt); break;
    case 'D': line_feed(vt); break;
    case 'E':
        vt->x = 0;
        line_feed(vt);
        break;
    case 'M': reverse_line_feed(vt); break;
    case 'c': reset(vt); break;
    default: break;
    }
}

static void character(struct vt *vt, uint8_t c)
{
    if (vt->code_left) {
        if ((c & 0xc0) == 0x80) {
            vt->code = vt->code << 6 | (c & 0x3f);
            if (--vt->code_left == 0)
                put_glyph(vt, wide_glyph(vt->code));
            return;
        }
        // not UTF-8 after all: the byte that seemed to begin a character is one of the
        // font's glyphs, as any byte is that UTF-8 has no use for
        vt->code_left = 0;
        put_glyph(vt, vt->code_first);
    }
    if (c < 0x80) {
        if (vt->graphics[vt->shifted] && c >= 0x60 && c < 0x7f)
            c = line_glyph(c);
        put_glyph(vt, c);
    } else if (c >= 0xc2 && c <= 0xf4) {
        vt->code_first = c;
        vt->code_left = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        vt->code = c & (c < 0xe0 ? 0x1f : c < 0xf0 ? 0x0f : 0x07);
    } else {
        put_glyph(vt, c);
    }
}

static void output(struct vt *vt, uint8_t c)
{
    // control characters act wherever they come, even inside an escape sequence
    if (c < 0x20 && vt->state != OSC && vt->state != OSC_ESCAPE) {
        if (vt->code_left) {
            vt->code_left = 0;
            put_glyph(vt, vt->code_first);
        }
        control(vt, c);
        return;
    }
    switch (vt->state) {
    case NORMAL:
        if (c != 0x7f)
            character(vt, c);
        break;
    case ESCAPE: escape(vt, c); break;
    case CSI:
        if (c >= '0' && c <= '9') {
            if (vt->nparam == 0)
                vt->nparam = 1;
            if (vt->nparam <= PARAMS && vt->param[vt->nparam - 1] < 1000)
                vt->param[vt->nparam - 1] = (uint16_t)(vt->param[vt->nparam - 1] * 10 + (c - '0'));
        } else if (c == ';') {
            if (vt->nparam == 0)
                vt->nparam = 1;
            if (vt->nparam < PARAMS)
                vt->nparam++;
        } else if (c == '?' || c == '>' || c == '=') {
            vt->private = 1;
        } else if (c >= 0x40) {
            vt->state = NORMAL;
            if (vt->nparam == 0)
                vt->nparam = 1;
            csi(vt, c);
        }
        break;
    case OSC:
        // a window title and the like, which run to a bell or to an escape and a backslash
        if (c == 0x07)
            vt->state = NORMAL;
        else if (c == 0x1b)
            vt->state = OSC_ESCAPE;
        break;
    case OSC_ESCAPE:
        vt->state = c == '\\' ? NORMAL : OSC;
        break;
    case CHARSET:
        vt->graphics[vt->private] = c == '0';
        vt->state = NORMAL;
        break;
    }
}

// Makes a terminal ready for its first use; fails only for want of memory.
static int prepare(struct vt *vt)
{
    if (vt->cells)
        return 0;
    vt->cells = kmalloc(MAX_ROWS * MAX_COLS * sizeof(struct cell));
    if (!vt->cells)
        return -ENOMEM;
    reset(vt);
    return 0;
}

static void set_geometry(void)
{
    cols = LCD_WIDTH / font.width;
    rows = LCD_HEIGHT / font.height;
    for (unsigned i = 0; i < VT_COUNT; i++) {
        struct vt *vt = &vts[i];

        if (vt->cells)
            reset(vt);
        tty_resize(&vt->tty, rows, cols);
    }
}

// Takes up the font a program has given, or the system's own again.
static void change_font(void)
{
    if (font.rows != font_default.rows)
        kfree((void *)font.rows);
    font = new_font;
    cursor_drawn = 0;
    set_geometry();
}

// Takes up the colours a program has given. A cell does not say whether its colour was asked for,
// so text that a program gave the same colour changes too.
static void change_colours(void)
{
    struct pimix_vt_colours old = colours;
    uint32_t state = irq_save();

    colours = new_colours;
    colours_waiting = 0;
    irq_restore(state);

    // with and without UNDERLINE, as they are and reversed
    const struct { uint8_t from, to; } map[] = {
        { old.text, colours.text },
        { old.bold, colours.bold },
        { (uint8_t)((old.text & 7) << 4), (uint8_t)((colours.text & 7) << 4) },
        { (uint8_t)((old.bold & 7) << 4), (uint8_t)((colours.bold & 7) << 4) },
    };

    for (unsigned i = 0; i < VT_COUNT; i++)
        for (unsigned n = 0; vts[i].cells && n < MAX_ROWS * MAX_COLS; n++) {
            uint8_t *attr = &vts[i].cells[n].attr;

            for (unsigned m = 0; m < sizeof map / sizeof map[0]; m++)
                if ((*attr & ~UNDERLINE) == map[m].from) {
                    *attr = (uint8_t)((*attr & UNDERLINE) | map[m].to);
                    break;
                }
        }
    redraw(seen);
}

static void show(struct vt *vt)
{
    if (vt == seen || prepare(vt) < 0)
        return;
    seen = vt;
    redraw(vt);
}

// Shows a terminal from where the keys have asked for.
static void move_view(struct vt *vt)
{
    uint32_t state = irq_save();
    int by = vt->back_wanted - vt->back;

    vt->back = vt->back_wanted;
    irq_restore(state);
    if (!by || !on_screen(vt))
        return;

    unsigned n = (unsigned)(by < 0 ? -by : by);

    if (n >= rows / 2) {
        redraw(vt);
        return;
    }

    // the panel moves its picture, and only the rows that brings into view are drawn
    unsigned first = by > 0 ? 0 : rows - n;

    lcd_scroll(-by * font.height);
    fill_exposed(vt, first, n);
    for (unsigned y = first; y < first + n; y++) {
        const struct cell *row = shown_row(vt, y);

        for (unsigned x = 0; x < cols; x++)
            draw_glyph(y, x, row[x], 0);
    }
}

// Acts on what has been written to a terminal; returns whether there was anything.
static int drain(struct vt *vt)
{
    uint8_t bytes[64];
    unsigned n = 0;
    uint32_t state = irq_save();

    if (!vt->tty.stopped) {
        unsigned before = vt->out_count;

        while (n < sizeof bytes && vt->out_count) {
            bytes[n++] = vt->out[vt->out_head];
            vt->out_head = (uint16_t)((vt->out_head + 1) % OUT_SIZE);
            vt->out_count--;
        }
        vt->working = n != 0;
        // writers that found the queue full are woken once there is room worth waking for
        if (before > OUT_SIZE / 2 && vt->out_count <= OUT_SIZE / 2)
            tty_output_ready(&vt->tty);
    }
    irq_restore(state);
    if (!n || prepare(vt) < 0)
        return n != 0;

    for (unsigned i = 0; i < n; i++)
        output(vt, bytes[i]);

    state = irq_save();
    vt->working = 0;
    if (!vt->out_count)
        tty_output_ready(&vt->tty);
    irq_restore(state);
    return 1;
}

// Shows what the kernel has logged on the first terminal.
static int drain_log(void)
{
    // whether the last of the log that was shown ended in the middle of a line
    static uint8_t within_line;
    char text[64];
    size_t n = klog_console_read(&log_pos, text, sizeof text);

    if (!n || prepare(&vts[0]) < 0)
        return 0;
    for (size_t i = 0; i < n; i++) {
        // a message starts on a line of its own, whatever a program has left on this one
        if (!within_line && vts[0].x != 0) {
            output(&vts[0], '\r');
            output(&vts[0], '\n');
        }
        if (text[i] == '\n')
            output(&vts[0], '\r');
        output(&vts[0], (uint8_t)text[i]);
        within_line = text[i] != '\n';
    }
    return 1;
}

static int work_waiting(void)
{
    if (log_waiting || blink_waiting || font_waiting || colours_waiting || asked.what || wanted != (uint8_t)(seen - vts) ||
        seen->back != seen->back_wanted)
        return 1;
    for (unsigned i = 0; i < VT_COUNT; i++)
        if (vts[i].out_count && !vts[i].tty.stopped)
            return 1;
    return 0;
}

static void blink(void *arg)
{
    (void)arg;
    blink_on ^= 1;
    blink_waiting = 1;
    waitq_wake_one(&wake);
    ktimer_start(&blink_timer, BLINK);
}

static void log_grew(int now)
{
    if (!now) {
        log_waiting = 1;
        waitq_wake_one(&wake);
        return;
    }
    if (!ready)
        return;
    // The machine is stopping: what it has to say is drawn from here, on the first terminal,
    // whatever the task was in the middle of.
    if (!stopping) {
        stopping = 1;
        pictures = 0;
        lcd_recover();
        seen = &vts[0];
        seen->back = seen->back_wanted = 0;
        redraw(seen);
    }
    while (drain_log())
        ;
}

static void console_task(void *arg)
{
    (void)arg;
    lcd_init();
    font = font_default;
    set_geometry();
    prepare(&vts[0]);
    redraw(&vts[0]);
    ready = vts[0].cells != NULL;
    klog_listen(log_grew);
    log_waiting = 1;
    ktimer_init(&blink_timer, blink, NULL);
    ktimer_start(&blink_timer, BLINK);

    for (;;) {
        uint32_t state = irq_save();

        while (!work_waiting())
            waitq_sleep(&wake, 0);
        blink_waiting = 0;
        log_waiting = 0;
        irq_restore(state);

        int wrote = 0;

        cursor_hide();
        if (font_waiting) {
            change_font();
            state = irq_save();
            font_waiting = 0;
            waitq_wake_all(&font_wait);
            irq_restore(state);
        }
        if (colours_waiting)
            change_colours();
        if (wanted != seen - vts) {
            show(&vts[wanted]);
            wanted = (uint8_t)(seen - vts);
        }
        move_view(seen);
        if (asked.what) {
            if (asked.what == ASK_TAKE) {
                pictures = 1;
                lcd_scroll_reset();
                lcd_fill(0, 0, LCD_WIDTH, LCD_HEIGHT, 0);
            } else if (asked.what == ASK_GIVE) {
                pictures = 0;
                redraw(seen);
            } else if (pictures) {
                lcd_draw(0, asked.y, LCD_WIDTH, asked.rows, asked.pixels);
            }
            state = irq_save();
            asked.what = ASK_NOTHING;
            waitq_wake_all(&asked_wait);
            irq_restore(state);
        }
        // The kernel's messages go first and whole, so that none is cut in two by what a
        // program writes. The terminals then get a share each in turn, so that one that is
        // written to without end does not keep the others waiting.
        for (int more = 1; more;) {
            more = 0;
            while (drain_log())
                more = 1;
            for (unsigned i = 0; i < VT_COUNT; i++)
                more |= drain(&vts[i]);
            wrote |= more;
            if (font_waiting || colours_waiting || asked.what || wanted != seen - vts || seen->back != seen->back_wanted)
                break;
        }
        if (seen->stale)
            redraw(seen);
        // the cursor stays lit while things are being written, and blinks once they stop
        if (wrote)
            blink_on = 1;
        cursor_show();
    }
}

static struct vt *of(struct tty *tty)
{
    return tty->driver_data;
}

static size_t room(struct tty *tty)
{
    return OUT_SIZE - of(tty)->out_count;
}

static void put(struct tty *tty, uint8_t c)
{
    struct vt *vt = of(tty);

    vt->out[(vt->out_head + vt->out_count++) % OUT_SIZE] = c;
}

static void start(struct tty *tty)
{
    (void)tty;
    waitq_wake_one(&wake);
}

static int busy(struct tty *tty)
{
    return of(tty)->out_count || of(tty)->working;
}

static void discard(struct tty *tty)
{
    of(tty)->out_count = 0;
    tty_output_ready(tty);
}

static int set_font(const struct pimix_vt_font *given)
{
    struct font f = font_default;

    if (given->count) {
        if (given->width < FONT_MIN_WIDTH || given->width > FONT_MAX_WIDTH || given->height < FONT_MIN_HEIGHT ||
            given->height > FONT_MAX_HEIGHT || given->count > 256u - given->first)
            return -EINVAL;

        size_t size = given->count * given->height;

        if (!user_readable(given->rows, size))
            return -EFAULT;

        uint8_t *copy = kmalloc(size);

        if (!copy)
            return -ENOMEM;
        memcpy(copy, given->rows, size);
        f = (struct font){ given->width, given->height, given->first, (uint16_t)given->count, copy };
    }

    // one change at a time is handed to the task that draws, which makes it between two
    // characters
    mutex_lock(&font_lock);

    uint32_t state = irq_save();

    new_font = f;
    font_waiting = 1;
    waitq_wake_one(&wake);
    while (font_waiting)
        waitq_sleep(&font_wait, 0);
    irq_restore(state);
    mutex_unlock(&font_lock);
    return 0;
}

static int can_be_read(uint8_t colour)
{
    return colour < 16 && (colour & 7);
}

static int set_colours(struct pimix_vt_colours given)
{
    if (!given.text)
        given.text = DEFAULT_FG;
    if (!given.bold)
        given.bold = BOLD_FG;
    if (!can_be_read(given.text) || !can_be_read(given.bold))
        return -EINVAL;

    uint32_t state = irq_save();

    new_colours = given;
    colours_waiting = 1;
    waitq_wake_one(&wake);
    irq_restore(state);
    return 0;
}

// Hands one thing to the task that draws and waits until it has done it.
static void ask(uint8_t what, unsigned y, unsigned count, const uint16_t *pixels)
{
    mutex_lock(&asked_lock);

    uint32_t state = irq_save();

    asked.y = y;
    asked.rows = count;
    asked.pixels = pixels;
    asked.what = what;
    waitq_wake_one(&wake);
    while (asked.what)
        waitq_sleep(&asked_wait, 0);
    irq_restore(state);
    mutex_unlock(&asked_lock);
}

int vt_pictures(int on)
{
    if (!ready || stopping)
        return -ENXIO;
    ask(on ? ASK_TAKE : ASK_GIVE, 0, 0, NULL);
    return 0;
}

void vt_draw_rows(unsigned y, unsigned count, const uint16_t *pixels)
{
    if (ready && !stopping && count && y < LCD_HEIGHT && count <= LCD_HEIGHT - y)
        ask(ASK_DRAW, y, count, pixels);
}

static int ioctl(struct tty *tty, unsigned long request, void *arg)
{
    struct pimix_vt_font given;

    (void)tty;
    switch (request) {
    case PIMIX_VTSETFONT:
        if (!user_readable(arg, sizeof given))
            return -EFAULT;
        memcpy(&given, arg, sizeof given);
        return set_font(&given);
    case PIMIX_VTGETCOLOURS:
        if (!user_writable(arg, sizeof new_colours))
            return -EFAULT;
        *(struct pimix_vt_colours *)arg = new_colours;
        return 0;
    case PIMIX_VTSETCOLOURS:
        if (!user_readable(arg, sizeof new_colours))
            return -EFAULT;
        return set_colours(*(const struct pimix_vt_colours *)arg);
    default:
        return -ENOTTY;
    }
}

static int shown(struct tty *tty)
{
    return tty == &vts[wanted].tty;
}

static const struct tty_driver driver = {
    .room = room,
    .put = put,
    .start = start,
    .busy = busy,
    .discard = discard,
    .ioctl = ioctl,
    .shown = shown,
};

struct tty *vt_tty(unsigned n)
{
    return n < VT_COUNT ? &vts[n].tty : NULL;
}

void vt_key(const char *bytes, size_t n)
{
    struct vt *vt = &vts[wanted];

    vt_scroll(VT_BOTTOM);
    for (size_t i = 0; i < n; i++)
        tty_input(&vt->tty, (uint8_t)bytes[i]);
}

void vt_switch(unsigned n)
{
    if (n >= VT_COUNT)
        return;

    uint32_t state = irq_save();

    wanted = (uint8_t)n;
    waitq_wake_one(&wake);
    poll_notify();
    irq_restore(state);
}

void vt_scroll(enum vt_scroll how)
{
    uint32_t state = irq_save();
    struct vt *vt = &vts[wanted];
    // a page leaves one row of the last on the screen, to read on from
    int back = vt->back_wanted, page = (int)rows - 1, most = rows_there() ? vt->kept_count : 0;

    switch (how) {
    case VT_LINE_UP: back++; break;
    case VT_LINE_DOWN: back--; break;
    case VT_PAGE_UP: back += page; break;
    case VT_PAGE_DOWN: back -= page; break;
    case VT_OLDEST: back = most; break;
    case VT_BOTTOM: back = 0; break;
    }
    // the frame buffer's device has the screen, and its program would not see it move
    if (pictures)
        back = 0;
    back = back < 0 ? 0 : back > most ? most : back;
    if (back != vt->back_wanted) {
        vt->back_wanted = (uint16_t)back;
        waitq_wake_one(&wake);
    }
    irq_restore(state);
}

int vt_scrolled_back(void)
{
    return vts[wanted].back_wanted != 0;
}

int vt_application_keys(void)
{
    return vts[wanted].application_keys;
}

int vt_init(void)
{
    static const char *const names[VT_COUNT] = { "tty0", "tty1", "tty2", "tty3" };

    // until the task has set the panel up, the size is what the font the system starts with
    // gives
    for (unsigned i = 0; i < VT_COUNT; i++) {
        tty_init(&vts[i].tty, &driver, &vts[i]);
        vts[i].tty.winsize.row = LCD_HEIGHT / font_default.height;
        vts[i].tty.winsize.col = LCD_WIDTH / font_default.width;

        int err = tty_register(&vts[i].tty, names[i]);

        if (err)
            return err;
    }
    if (!kthread_create("console", console_task, NULL, PRIO_KERNEL, KSTACK_SIZE))
        return -ENOMEM;
    return 0;
}
