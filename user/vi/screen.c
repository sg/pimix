// The terminal: what vi shows on it, and the keys that come from it.
//
// Lines wider than the screen go on to the next row. What the screen shows is kept, a number
// for each place on it, so that only what has changed is sent, which is what a serial port has
// the time for.

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "vi.h"

#define MOST_ROWS 120
#define MOST_COLS 250
#define SEQUENCE_MS 50

int rows, cols;
size_t cursor, want_col;
int mode;
bool failed;

static uint16_t *shown;
static size_t shown_room;
static uint32_t shown_hash[MOST_ROWS];
static char shown_status[MOST_COLS * 2];
// rows of the top line that are above the screen, when it has more than the screen does
static size_t top_skip;

static char message[200];
static bool message_stands_out;

static struct termios modes;
static bool raw;
static volatile sig_atomic_t resized, continued;

static char out_buffer[512];
static size_t out_len;

// ---- output

void screen_flush(void)
{
    size_t done = 0;

    while (done < out_len) {
        ssize_t n = write(1, out_buffer + done, out_len - done);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        done += (size_t)n;
    }
    out_len = 0;
}

void screen_out(const char *s, size_t n)
{
    while (n--) {
        if (out_len == sizeof out_buffer)
            screen_flush();
        out_buffer[out_len++] = *s++;
    }
}

static void outf(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void outf(const char *format, ...)
{
    char text[48];
    va_list args;

    va_start(args, format);
    int n = vsnprintf(text, sizeof text, format, args);
    va_end(args);
    screen_out(text, (size_t)n);
}

static void out_code(uint32_t c)
{
    char s[3];

    if (c < 0x80) {
        s[0] = (char)c;
        screen_out(s, 1);
    } else if (c < 0x800) {
        s[0] = (char)(0xc0 | c >> 6);
        s[1] = (char)(0x80 | (c & 0x3f));
        screen_out(s, 2);
    } else {
        s[0] = (char)(0xe0 | c >> 12);
        s[1] = (char)(0x80 | (c >> 6 & 0x3f));
        s[2] = (char)(0x80 | (c & 0x3f));
        screen_out(s, 3);
    }
}

void beep(void)
{
    screen_out("\a", 1);
}

void say(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vsnprintf(message, sizeof message, format, args);
    va_end(args);
    message_stands_out = false;
}

void complain(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vsnprintf(message, sizeof message, format, args);
    va_end(args);
    message_stands_out = true;
    failed = true;
    keys_stop();
}

// ---- the terminal

static void on_resize(int sig)
{
    (void)sig;
    resized = 1;
}

static void on_continue(int sig)
{
    (void)sig;
    continued = 1;
}

static void on_end(int sig)
{
    (void)sig;
    // a terminal left as the editor has it would neither echo nor take whole lines
    if (raw)
        tcsetattr(0, TCSANOW, &modes);
    _exit(1);
}

static void set_raw(void)
{
    struct termios t = modes;

    t.c_iflag &= ~(tcflag_t)(IXON | ICRNL | INLCR | ISTRIP);
    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(0, TCSADRAIN, &t);
    raw = true;
}

static void take_size(void)
{
    struct winsize ws;

    resized = 0;
    rows = 24;
    cols = 80;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row && ws.ws_col) {
        rows = ws.ws_row;
        cols = ws.ws_col;
    }
    rows = rows < 3 ? 2 : rows > MOST_ROWS ? MOST_ROWS - 1 : rows - 1;
    cols = cols < 12 ? 12 : cols > MOST_COLS ? MOST_COLS : cols;

    size_t need = (size_t)rows * (size_t)cols;

    if (need > shown_room) {
        uint16_t *more = realloc(shown, need * sizeof *shown);

        if (more) {
            shown = more;
            shown_room = need;
        } else {
            // the rest of a screen that there is no memory for stays empty
            rows = (int)(shown_room / (size_t)cols);
        }
    }
    top_skip = 0;
    screen_redraw();
}

bool screen_start(void)
{
    struct sigaction resize = { .sa_handler = on_resize }, back = { .sa_handler = on_continue };

    if (tcgetattr(0, &modes) < 0) {
        fprintf(stderr, "vi: not on a terminal\n");
        return false;
    }
    take_size();
    if (!shown) {
        fprintf(stderr, "vi: not enough memory\n");
        return false;
    }
    sigaction(SIGWINCH, &resize, NULL);
    sigaction(SIGCONT, &back, NULL);
    signal(SIGTERM, on_end);
    signal(SIGHUP, on_end);
    set_raw();
    outf("\033[?1049h");
    return true;
}

void screen_stop(void)
{
    outf("\033[%d;1H\033[K\033[?1049l", rows + 1);
    screen_flush();
    tcsetattr(0, TCSADRAIN, &modes);
    raw = false;
}

void screen_suspend(void)
{
    outf("\033[%d;1H\033[K", rows + 1);
    screen_flush();
    tcsetattr(0, TCSADRAIN, &modes);
    raw = false;
}

void screen_resume(void)
{
    tcgetattr(0, &modes);
    set_raw();
    take_size();
}

// ---- what a character looks like

// Characters that terminals do not all show in one place, which are shown by their numbers.
static bool odd_width(int c)
{
    return (c >= 0x300 && c < 0x370) || (c >= 0x1100 && c < 0x1160) || (c >= 0x200b && c < 0x2010) ||
           (c >= 0x2028 && c < 0x2030) || (c >= 0x20d0 && c < 0x2100) || (c >= 0x2e80 && c < 0xa4d0) ||
           (c >= 0xac00 && c < 0xd7a4) || (c >= 0xe000 && c < 0xf000) || (c >= 0xf900 && c < 0xfb00) ||
           (c >= 0xfe00 && c < 0xfe70) || c >= 0xff00;
}

// What the character at pos takes on the screen if it begins in a column; its length in len.
static int cells_of(size_t pos, size_t col, uint16_t *out, size_t *len)
{
    int c = char_at(pos, len), n = 0;

    if (c == '\t' && !opt.list) {
        n = opt.tabstop - (int)(col % (size_t)opt.tabstop);
        for (int i = 0; i < n; i++)
            out[i] = ' ';
        return n;
    }
    if (c == '\n') {
        out[0] = '$';
        return opt.list ? 1 : 0;
    }
    if (c >= ' ' && c < 0x7f) {
        out[0] = (uint16_t)c;
        return 1;
    }
    if (c >= 0 && c <= 0x7f) {
        out[0] = '^';
        out[1] = (uint16_t)(c ^ 0x40);
        return 2;
    }
    if (c >= 0xa0 && c != 0xad && !odd_width(c)) {
        out[0] = (uint16_t)c;
        return 1;
    }

    char text[12];

    n = snprintf(text, sizeof text, c < 0 ? "<%02x>" : "<%04x>", c < 0 ? text_at(pos) : c);
    for (int i = 0; i < n; i++)
        out[i] = (uint16_t)text[i];
    return n;
}

#define MOST_CELLS 32

size_t column_of(size_t pos)
{
    size_t col = 0, len;
    uint16_t cells[MOST_CELLS];

    for (size_t at = line_start(pos); at < pos; at += len)
        col += (size_t)cells_of(at, col, cells, &len);
    return col;
}

size_t cursor_column(size_t pos)
{
    size_t col = column_of(pos), len;
    uint16_t cells[MOST_CELLS];

    if (mode == MODE_COMMAND && !opt.list && text_at(pos) == '\t')
        col += (size_t)cells_of(pos, col, cells, &len) - 1;
    return col;
}

size_t pos_in_column(size_t line, size_t want, bool insert)
{
    size_t at = line, col = 0, end = line_end(line);
    uint16_t cells[MOST_CELLS];

    while (at < end) {
        size_t len;

        col += (size_t)cells_of(at, col, cells, &len);
        if (col > want)
            return at;
        at += len;
    }
    return insert || end == line ? end : prev_char(end);
}

// ---- lines and rows

static size_t gutter(void)
{
    size_t digits = 3;

    if (!opt.number)
        return 0;
    for (size_t n = 1000; n <= text_lines; n *= 10)
        digits++;
    return digits + 1;
}

static size_t width(void)
{
    return (size_t)cols - gutter();
}

size_t rows_of(size_t line)
{
    size_t end = line_end(line), cells = column_of(end) + (opt.list ? 1 : 0), n = (cells + width() - 1) / width();

    // the cursor past the end of a line that fills its rows needs another
    if (mode != MODE_COMMAND && cursor == end && cells && cells % width() == 0)
        n++;
    return n ? n : 1;
}

// How far down from the top of the screen a line is, or NOWHERE if more than most rows.
static size_t rows_down_to(size_t line, size_t most)
{
    size_t down = 0;

    for (size_t at = marks[MARK_TOP]; at < line; at = line_next(at)) {
        down += rows_of(at) - (at == marks[MARK_TOP] ? top_skip : 0);
        if (down > most)
            return NOWHERE;
    }
    return down;
}

// Makes the top line one that leaves at most so many rows above a line.
static void top_above(size_t line, size_t above)
{
    size_t top = line;

    while (top > 0) {
        size_t before = line_start(top - 1), n = rows_of(before);

        if (n > above)
            break;
        above -= n;
        top = before;
    }
    marks[MARK_TOP] = top;
    top_skip = 0;
}

static void show_cursor_line(void)
{
    size_t line = line_start(cursor), need = rows_of(line), screen = (size_t)rows, top;

    marks[MARK_TOP] = top = line_start(marks[MARK_TOP] < text_len ? marks[MARK_TOP] : text_len - 1);
    if (need > screen) {
        size_t row = cursor_column(cursor) / width();

        if (line != top)
            top_skip = 0;
        marks[MARK_TOP] = line;
        if (row < top_skip)
            top_skip = row;
        if (row >= top_skip + screen)
            top_skip = row - screen + 1;
        return;
    }
    if (line == top)
        top_skip = 0;
    if (line < top) {
        size_t up = 0;

        for (size_t at = line; at < top && up <= screen; at = line_next(at))
            up += rows_of(at);
        if (up > screen)
            top_above(line, (screen - need) / 2);
        else
            marks[MARK_TOP] = line;
        top_skip = 0;
        return;
    }

    size_t down = rows_down_to(line, 2 * screen);

    if (down == NOWHERE)
        top_above(line, (screen - need) / 2);
    else if (down + need > screen)
        top_above(line, screen - need);
}

void scroll_cursor_to(int row)
{
    size_t line = line_start(cursor), need = rows_of(line), room = need < (size_t)rows ? (size_t)rows - need : 0;

    top_above(line, row == 0 ? 0 : row == -1 ? room / 2 : room);
}

int screen_lines(void)
{
    size_t used = 0;
    int n = 0;

    show_cursor_line();
    for (size_t at = marks[MARK_TOP]; at < text_len; at = line_next(at)) {
        used += rows_of(at) - (n ? 0 : top_skip);
        if (used > (size_t)rows)
            break;
        n++;
    }
    return n ? n : 1;
}

size_t screen_line(int n)
{
    size_t at = marks[MARK_TOP];

    while (n-- > 0 && line_next(at) < text_len)
        at = line_next(at);
    return at;
}

bool scroll_lines(long n)
{
    size_t top;
    long moved = 0;

    show_cursor_line();
    top = marks[MARK_TOP];
    for (; moved < n && line_next(top) < text_len; moved++)
        top = line_next(top);
    for (; moved > n && top > 0; moved--)
        top = line_start(top - 1);
    if (!moved)
        return false;
    marks[MARK_TOP] = top;
    top_skip = 0;
    if (cursor < top) {
        cursor = pos_in_column(top, want_col, false);
    } else {
        size_t down = rows_down_to(line_start(cursor), (size_t)rows);

        if (down == NOWHERE || down + rows_of(line_start(cursor)) > (size_t)rows) {
            size_t last = top, used = rows_of(top);

            while (line_next(last) < text_len && (used += rows_of(line_next(last))) <= (size_t)rows)
                last = line_next(last);
            cursor = pos_in_column(last, want_col, false);
        }
    }
    return true;
}

// ---- drawing

struct walk {
    size_t line, at, col;
    size_t row;       // of the line
    size_t left;      // rows that the line still has
    int cut;          // cells of the character at at that the row before had room for
    bool no_room;     // the line at the bottom does not fit
};

// Puts the next row in cells, which it fills, and returns how many are used.
static int make_row(struct walk *w, uint16_t *cells, int rows_left)
{
    int n = 0, first = (int)gutter();
    uint16_t some[MOST_CELLS];

    for (int i = 0; i < cols; i++)
        cells[i] = ' ';
    if (w->line >= text_len || w->no_room) {
        cells[0] = w->no_room ? '@' : '~';
        return 1;
    }
    if (!w->left) {
        w->left = rows_of(w->line);
        w->at = w->line;
        w->row = 0;
        w->col = 0;
        w->cut = 0;
        if (w->left > (size_t)rows_left && w->line != marks[MARK_TOP]) {
            w->no_room = true;
            cells[0] = '@';
            return 1;
        }
    }
    if (first && !w->row) {
        char text[16];

        n = snprintf(text, sizeof text, "%*u ", first - 1, (unsigned)line_number(w->line));
        for (int i = 0; i < n; i++)
            cells[i] = (uint16_t)text[i];
    }
    n = first;
    while (n < cols) {
        size_t len;
        bool end = text_at(w->at) == '\n';
        int count = cells_of(w->at, w->col, some, &len), i = w->cut;

        while (i < count && n < cols)
            cells[n++] = some[i++];
        if (i < count) {
            w->cut = i;
            break;
        }
        w->cut = 0;
        if (end)
            break;
        w->col += (size_t)count;
        w->at += len;
    }
    w->row++;
    if (!--w->left)
        w->line = line_next(w->line);
    return n;
}

static void walk_from_top(struct walk *w)
{
    uint16_t cells[MOST_COLS];

    memset(w, 0, sizeof *w);
    w->line = marks[MARK_TOP];
    for (size_t i = 0; i < top_skip; i++)
        make_row(w, cells, rows);
}

static uint32_t hash_of(const uint16_t *cells, int n)
{
    uint32_t h = 2166136261u;

    while (n > 0 && cells[n - 1] == ' ')
        n--;
    for (int i = 0; i < n; i++)
        h = (h ^ cells[i]) * 16777619u;
    return h;
}

void screen_redraw(void)
{
    static const uint16_t blank[1] = { ' ' };

    outf("\033[r\033[m\033[2J");
    for (size_t i = 0; i < (size_t)rows * (size_t)cols; i++)
        shown[i] = ' ';
    for (int r = 0; r < rows; r++)
        shown_hash[r] = hash_of(blank, 1);
    shown_status[0] = '\0';
}

// Has the terminal move rows that are only in another place, which is less to send than they are.
static void move_rows(const uint32_t *wanted)
{
    int first = 0, last = rows - 1, best = 0, by = 0;
    uint32_t blank = hash_of(NULL, 0);

    while (first < rows && wanted[first] == shown_hash[first])
        first++;
    while (last > first && wanted[last] == shown_hash[last])
        last--;
    for (int s = 1; s < last - first; s++) {
        int up = 0, down = 0;

        for (int r = first; r + s <= last; r++) {
            up += wanted[r] == shown_hash[r + s] && wanted[r] != blank && wanted[r] != shown_hash[r];
            down += wanted[r + s] == shown_hash[r] && wanted[r + s] != blank && wanted[r + s] != shown_hash[r + s];
        }
        if (up > best) {
            best = up;
            by = s;
        }
        if (down > best) {
            best = down;
            by = -s;
        }
    }
    if (best < 2)
        return;

    size_t w = (size_t)cols, count = (size_t)(last - first + 1), n = (size_t)(by > 0 ? by : -by), stay = count - n;
    uint16_t *area = shown + (size_t)first * w;
    size_t empty = by > 0 ? stay : 0;

    outf("\033[%d;%dr\033[%d;1H\033[%d%c\033[r", first + 1, last + 1, first + 1, (int)n, by > 0 ? 'M' : 'L');
    if (by > 0) {
        memmove(area, area + n * w, stay * w * sizeof *area);
        memmove(shown_hash + first, shown_hash + first + n, stay * sizeof *shown_hash);
    } else {
        memmove(area + n * w, area, stay * w * sizeof *area);
        memmove(shown_hash + first + n, shown_hash + first, stay * sizeof *shown_hash);
    }
    for (size_t i = 0; i < n * w; i++)
        area[empty * w + i] = ' ';
    for (size_t i = 0; i < n; i++)
        shown_hash[(size_t)first + empty + i] = blank;
}

static void draw_row(int r, const uint16_t *cells)
{
    uint16_t *old = shown + (size_t)r * (size_t)cols;
    int from = 0, to = cols, used = cols;

    while (from < cols && old[from] == cells[from])
        from++;
    if (from == cols)
        return;
    while (to > from && old[to - 1] == cells[to - 1])
        to--;
    while (used > 0 && cells[used - 1] == ' ')
        used--;
    outf("\033[%d;%dH", r + 1, from + 1);
    for (int i = from; i < to && i < used; i++)
        out_code(cells[i]);
    if (to > used)
        outf("\033[K");
    memcpy(old, cells, (size_t)cols * sizeof *cells);
}

static void draw_status(void)
{
    char text[MOST_COLS * 2], where[64];
    size_t line = line_number(cursor), used = 0;
    int left, n, room;

    snprintf(where, sizeof where, "%s%u/%u,%u %u%%", mode == MODE_INSERT ? "INSERT " : mode == MODE_REPLACE ? "REPLACE " : "",
             (unsigned)line, (unsigned)(text_none ? 0 : text_lines), (unsigned)cursor_column(cursor) + 1,
             (unsigned)(line * 100 / text_lines));
    room = cols - 1 - (int)strlen(where);
    if (room < 12)
        room = cols - 1;

    // the first byte tells how it is drawn, so that a change of that alone is seen as one
    text[0] = message[0] && message_stands_out ? '!' : ' ';
    if (message[0])
        n = snprintf(text + 1, sizeof text - 1, "%s", message);
    else
        n = snprintf(text + 1, sizeof text - 1, "%s%s%s", file_name ? file_name : "[No name]", opt.readonly ? " [RO]" : "",
                     text_changed ? " [+]" : "");
    if (n > (int)sizeof text - 2)
        n = (int)sizeof text - 2;
    // a character of several bytes takes one place, and a long message has the whole row
    left = message[0] ? cols - 1 : room - 1;
    for (int i = 1; i <= n; i++) {
        if (((unsigned char)text[i] & 0xc0) != 0x80 && (int)used++ == left) {
            text[i] = '\0';
            used--;
            break;
        }
        if ((unsigned char)text[i] < ' ' || text[i] == 0x7f)
            text[i] = '?';
    }
    n = (int)strlen(text);
    if ((int)used < room && room < cols - 1 && (size_t)n + (size_t)room + sizeof where < sizeof text)
        snprintf(text + n, sizeof text - (size_t)n, "%*s%s", room - (int)used, "", where);
    if (strcmp(text, shown_status) == 0)
        return;
    strcpy(shown_status, text);
    outf("\033[%d;1H%s", rows + 1, text[0] == '!' ? "\033[7m" : "");
    if (text[0] == '!') {
        // only the message stands out, not where the cursor is
        screen_out(text + 1, (size_t)n - 1);
        outf("\033[m");
        screen_out(text + n, strlen(text + n));
    } else {
        screen_out(text + 1, strlen(text + 1));
    }
    outf("\033[K");
}

static void place_cursor(size_t pos)
{
    size_t line = line_start(pos), col = cursor_column(pos), row = rows_down_to(line, (size_t)rows);

    if (row == NOWHERE)
        return;
    row += col / width() - (line == marks[MARK_TOP] ? top_skip : 0);
    if (row < (size_t)rows)
        outf("\033[%u;%uH", (unsigned)row + 1, (unsigned)(gutter() + col % width()) + 1);
}

void screen_refresh(void)
{
    uint32_t wanted[MOST_ROWS];
    uint16_t cells[MOST_COLS];
    struct walk w;
    int differ = 0;

    show_cursor_line();
    walk_from_top(&w);
    for (int r = 0; r < rows; r++) {
        make_row(&w, cells, rows - r);
        wanted[r] = hash_of(cells, cols);
        differ += wanted[r] != shown_hash[r];
    }
    if (differ > 2)
        move_rows(wanted);
    if (differ) {
        walk_from_top(&w);
        for (int r = 0; r < rows; r++) {
            make_row(&w, cells, rows - r);
            if (wanted[r] != shown_hash[r])
                draw_row(r, cells);
            shown_hash[r] = wanted[r];
        }
    }
    draw_status();
    place_cursor(cursor);
    screen_flush();
}

void screen_match(size_t pos)
{
    struct pollfd input = { .fd = 0, .events = POLLIN };

    screen_refresh();
    if (rows_down_to(line_start(pos), (size_t)rows) == NOWHERE || pos < marks[MARK_TOP])
        return;
    place_cursor(pos);
    screen_flush();
    poll(&input, 1, 500);
}

// ---- keys

#define PLAYS 3

static struct {
    int k;
    size_t from, to, at;
    unsigned times;
} plays[PLAYS];
static int playing;

bool keys_keep;
int keys_kept;

static unsigned char in_buffer[64];
static int in_at, in_len;
static int put_back = -1;

bool keys_repeat(int k, size_t from, size_t to, unsigned times)
{
    if (playing == PLAYS || from >= to || !times)
        return false;
    plays[playing].k = k;
    plays[playing].from = plays[playing].at = from;
    plays[playing].to = to;
    plays[playing++].times = times;
    return true;
}

void keys_stop(void)
{
    playing = 0;
}

bool keys_repeating(void)
{
    return playing > 0;
}

void keys_place(int *k, size_t *at)
{
    if (playing) {
        *k = plays[playing - 1].k;
        *at = plays[playing - 1].at;
    } else {
        *k = KEEP_KEYS + keys_kept;
        *at = keep_len(*k);
    }
}

void keys_put_back(int key)
{
    put_back = key;
}

static int played_key(void)
{
    int c;

    if (!playing)
        return -1;

    int now = playing - 1;
    const char *keys = keep_data(plays[now].k);

    c = (unsigned char)keys[plays[now].at++];
    if (c == 0xff) {
        c = (unsigned char)keys[plays[now].at++];
        c = c == 0xff ? c : KEY_UP + c;
    }
    // done with at once, so that nothing seems to be waiting after the last
    if (plays[now].at >= plays[now].to) {
        plays[now].at = plays[now].from;
        if (!--plays[now].times)
            playing--;
    }
    return c;
}

bool keys_waiting(void)
{
    struct pollfd input = { .fd = 0, .events = POLLIN };

    return playing || put_back >= 0 || in_at < in_len || (poll(&input, 1, 0) > 0 && input.revents);
}

// The next byte, or -1 if none comes in the time given; for ever if that is negative.
static int read_byte(int ms)
{
    struct pollfd input = { .fd = 0, .events = POLLIN };

    while (in_at == in_len) {
        ssize_t n;

        if (ms >= 0 && poll(&input, 1, ms) == 0)
            return -1;
        n = read(0, in_buffer, sizeof in_buffer);
        if (n > 0) {
            in_at = 0;
            in_len = (int)n;
        } else if (n == 0 || errno != EINTR) {
            // the terminal has gone
            if (raw)
                tcsetattr(0, TCSANOW, &modes);
            exit(1);
        } else if (continued) {
            continued = 0;
            screen_resume();
            screen_refresh();
        } else if (resized) {
            take_size();
            screen_refresh();
        }
    }
    return in_buffer[in_at++];
}

static int read_sequence(void)
{
    static const struct {
        char text[6];
        uint16_t key;
    } sequences[] = {
        { "[A", KEY_UP },        { "[B", KEY_DOWN },        { "[C", KEY_RIGHT },        { "[D", KEY_LEFT },
        { "OA", KEY_UP },        { "OB", KEY_DOWN },        { "OC", KEY_RIGHT },        { "OD", KEY_LEFT },
        { "[H", KEY_HOME },      { "[F", KEY_END },         { "OH", KEY_HOME },         { "OF", KEY_END },
        { "[1~", KEY_HOME },     { "[7~", KEY_HOME },       { "[4~", KEY_END },         { "[8~", KEY_END },
        { "[2~", KEY_INSERT },   { "[3~", KEY_DELETE },     { "[5~", KEY_PAGE_UP },     { "[6~", KEY_PAGE_DOWN },
        { "[1;2C", KEY_WORD_RIGHT }, { "[1;2D", KEY_WORD_LEFT }, { "[1;5C", KEY_WORD_RIGHT }, { "[1;5D", KEY_WORD_LEFT },
    };
    char text[8];
    size_t len = 0;
    int c = read_byte(SEQUENCE_MS);

    if (c < 0)
        return ESC;
    if (c != '[' && c != 'O') {
        in_at--;
        return ESC;
    }
    text[len++] = (char)c;
    c = read_byte(SEQUENCE_MS);
    // O alone opens a line, if Esc was typed just before it
    if (c < 0 || (text[0] == 'O' && !strchr("ABCDHFPQRS", c))) {
        if (c >= 0)
            in_at--;
        put_back = text[0];
        return ESC;
    }
    text[len++] = (char)c;
    while ((c < '@' || (len == 2 && c == '[')) && (c = read_byte(SEQUENCE_MS)) >= 0)
        if (len < sizeof text - 1)
            text[len++] = (char)c;
    text[len] = '\0';
    for (size_t i = 0; i < sizeof sequences / sizeof *sequences; i++)
        if (strncmp(text, sequences[i].text, sizeof sequences[i].text) == 0 && len <= sizeof sequences[i].text)
            return sequences[i].key;
    return KEY_NONE;
}

int read_key(void)
{
    int c = played_key();

    if (c >= 0)
        return c;
    if (put_back >= 0) {
        c = put_back;
        put_back = -1;
    } else {
        do {
            c = read_byte(-1);
            if (c == ESC)
                c = read_sequence();
        } while (c == KEY_NONE);
    }
    if (keys_keep) {
        char kept[2] = { (char)0xff, (char)(c >= KEY_UP ? c - KEY_UP : c) };

        if (c >= KEY_UP || c == 0xff)
            keys_keep = keep_add(KEEP_KEYS + keys_kept, kept, 2);
        else
            keys_keep = keep_add(KEEP_KEYS + keys_kept, kept + 1, 1);
    }
    return c;
}

// ---- lines typed at the bottom

static void draw_typed(const char *prompt, const char *line, size_t len, size_t at)
{
    size_t room = (size_t)cols - 1 - strlen(prompt), from = 0, places = 0;

    // so much of it is left out at the start that the cursor is on the screen
    for (size_t i = at; i > 0 && places < room - 1; i--) {
        places += ((unsigned char)line[i - 1] & 0xc0) != 0x80;
        from = i - 1;
    }
    outf("\033[%d;1H", rows + 1);
    screen_out(prompt, strlen(prompt));

    size_t used = 0, cursor_at = 0;

    for (size_t i = from; i < len; i++) {
        unsigned char c = (unsigned char)line[i];

        if (i == at)
            cursor_at = used;
        if ((c & 0xc0) != 0x80 && used++ == room)
            break;
        if (c < ' ' || c == 0x7f)
            c = '?';
        screen_out((char *)&c, 1);
    }
    if (at == len)
        cursor_at = used;
    outf("\033[K\033[%d;%uH", rows + 1, (unsigned)(strlen(prompt) + cursor_at) + 1);
    screen_flush();
}

// The line typed so many before the last, or NULL.
static char *line_before(int k, int back, size_t *len)
{
    char *s = keep_data(k), *end = s + keep_len(k);

    while (end > s) {
        char *start = end - 1;

        while (start > s && start[-1] != '\n')
            start--;
        if (!--back) {
            *len = (size_t)(end - 1 - start);
            return start;
        }
        end = start;
    }
    return NULL;
}

static void remember_line(int k, const char *line, size_t len)
{
    size_t had;
    char *last = line_before(k, 1, &had);

    if (!len || (last && had == len && memcmp(last, line, len) == 0))
        return;
    while (keep_len(k) + len > 1024) {
        char *s = keep_data(k), *next = memchr(s, '\n', keep_len(k));
        size_t cut = next ? (size_t)(next - s) + 1 : keep_len(k);

        memmove(s, s + cut, keep_len(k) - cut);
        keep_cut(k, keep_len(k) - cut);
    }
    if (keep_add(k, line, len))
        keep_add(k, "\n", 1);
}

bool read_line(const char *prompt, char *line, size_t size, int history)
{
    size_t len = strlen(line), at = len;
    int back = 0;
    bool done = false, ok = true, quoted = false;

    shown_status[0] = '\0';
    while (!done) {
        int c;

        if (!keys_waiting())
            draw_typed(prompt, line, len, at);
        c = read_key();
        if (quoted && c < KEY_UP) {
            quoted = false;
        } else if (c == KEY_CTRL('V')) {
            quoted = true;
            continue;
        } else if (c == '\r' || c == '\n') {
            break;
        } else if (c == ESC || c == KEY_CTRL('C')) {
            ok = false;
            break;
        } else if (c == '\b' || c == 0x7f || c == KEY_CTRL('W') || c == KEY_CTRL('U')) {
            size_t to = at;

            if (!len) {
                ok = false;
                break;
            }
            if (c == KEY_CTRL('U')) {
                at = 0;
            } else if (c == KEY_CTRL('W')) {
                while (at > 0 && line[at - 1] == ' ')
                    at--;
                while (at > 0 && line[at - 1] != ' ')
                    at--;
            } else if (at > 0) {
                do
                    at--;
                while (at > 0 && ((unsigned char)line[at] & 0xc0) == 0x80);
            }
            memmove(line + at, line + to, len - to + 1);
            len -= to - at;
            continue;
        } else if (c == KEY_LEFT) {
            while (at > 0 && ((unsigned char)line[--at] & 0xc0) == 0x80)
                ;
            continue;
        } else if (c == KEY_RIGHT) {
            while (at < len && ((unsigned char)line[++at] & 0xc0) == 0x80)
                ;
            continue;
        } else if (c == KEY_HOME) {
            at = 0;
            continue;
        } else if (c == KEY_END) {
            at = len;
            continue;
        } else if (c == KEY_DELETE) {
            size_t to = at;

            while (to < len && ((unsigned char)line[++to] & 0xc0) == 0x80)
                ;
            memmove(line + at, line + to, len - to + 1);
            len -= to - at;
            continue;
        } else if (c == KEY_UP || c == KEY_DOWN) {
            size_t n = 0;
            int to = back + (c == KEY_UP ? 1 : -1);
            const char *s = to > 0 ? line_before(history, to, &n) : NULL;

            if (to >= 0 && (s || !to) && n < size) {
                memcpy(line, s ? s : "", n);
                line[n] = '\0';
                at = len = n;
                back = to;
            }
            continue;
        } else if (c >= KEY_UP) {
            continue;
        }
        if (len + 1 < size && c) {
            memmove(line + at + 1, line + at, len - at + 1);
            line[at++] = (char)c;
            len++;
        }
    }
    if (ok)
        remember_line(history, line, len);
    return ok;
}

void press_enter(void)
{
    int c;

    // below the text when it is on the screen, and below what a command wrote when that is
    if (raw)
        outf("\033[%d;1H", rows + 1);
    set_raw();
    outf("\r\n[Press Enter] ");
    screen_flush();
    do
        c = read_key();
    while (c != '\r' && c != '\n' && c != ESC && c != ' ' && c != ':');
    if (c == ':')
        keys_put_back(c);
}
