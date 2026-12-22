// The line editor: what is typed at a terminal is kept here and drawn again as it changes, so
// that the cursor keys can move through it, Up and Down can bring back lines from the history,
// Ctrl-R can search it, and Tab can complete a word. The terminal is in raw mode only while a
// line is being typed; the signal keys still send their signals.
//
// Places on the screen are counted in columns from the start of the prompt's last line, one for
// each character. Terminals wait to wrap until a character comes after the last column of a row,
// as the VT100 did, so what is typed at the end of the line is simply written, and the text is
// drawn again only from where something before its end changed.

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include "edit.h"
#include "input.h"
#include "sh.h"

#define KEY_CTRL(c) ((c) & 0x1f)
// how long the rest of a key's escape sequence may take to arrive, and a terminal's answer
#define SEQUENCE_MS 50
#define ANSWER_MS   250
// The cursor is sent as far right as it goes and the terminal asked where it is, then the cursor
// is put back: the column it gives is the terminal's width.
#define WIDTH_QUESTION "\0337\033[999C\033[6n\0338"
// more names than this are listed only if the user says so
#define LIST_ASK 100

enum {
    K_EOF = -1,
    K_ERROR = -2,
    K_INTERRUPT = -3,
    // a signal that has a trap set for it
    K_TRAP = -4,
    K_TIMEOUT = -5,
    // a key that does nothing here
    K_NONE = 0x100,
    K_UP,
    K_DOWN,
    K_LEFT,
    K_RIGHT,
    K_HOME,
    K_END,
    K_DELETE,
    K_WORD_LEFT,
    K_WORD_RIGHT,
    K_KILL_WORD,
    K_RUBOUT_WORD,
    K_ESCAPE,
    // the terminal's answer to the question about its width, which came after it was waited for
    K_WIDTH,
};

struct editor {
    int fd;
    int serial;
    const char *prompt;
    // the prompt's last line, which is drawn again with the text, and the columns it takes
    const char *last_line;
    size_t prompt_cols;
    struct buf text;
    // the byte of the text that the cursor is at
    size_t pos;
    size_t cols;
    // the width in the answer that K_WIDTH stands for
    size_t answered;
    // where the terminal's cursor is, whether it is waiting to wrap after the last column of a
    // full row, and where what has been drawn ends
    size_t at;
    int pending;
    size_t drawn;
    struct buf out;
    // the line of the history that is shown, or history_count() for the line being typed, and
    // what has been typed into each line that was left, kept until this line is finished
    int shown;
    char **changed;
    int count;
    // Tab was the last key, and found nothing more to add
    int tabs;
};

// What was read from the terminal and not yet used: keys typed while it was being asked its width.
// It is kept from one line to the next.
static unsigned char ahead[64];
static size_t nahead;
// what the last of the keys that cut text cut, for Ctrl-Y
static struct buf killed;
// how many questions about the width in a row the terminal has not answered in time; one that
// never answers is not asked again after a few, so that it costs no more than that
static int unanswered;

int edit_usable(int fd)
{
    const char *term = var_get("TERM");

    return sh.opt_emacs && isatty(fd) && isatty(2) && !(term && strcmp(term, "dumb") == 0);
}

static int continuation(int c)
{
    return ((unsigned char)c & 0xc0) == 0x80;
}

static size_t width_of(const char *s, size_t n)
{
    size_t cols = 0;

    for (size_t i = 0; i < n; i++)
        if (!continuation(s[i]))
            cols++;
    return cols;
}

// The columns a line of a prompt takes, leaving out escape sequences such as those for colours.
static size_t prompt_width(const char *s)
{
    size_t cols = 0;

    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;

        if (c == 0x1b && s[1] == '[') {
            for (s += 2; *s && !(*s >= 0x40 && *s <= 0x7e); s++)
                ;
            if (!*s)
                break;
        } else if (c == 0x1b && s[1]) {
            s++;
        } else if (c >= ' ' && c != 0x7f && !continuation(c)) {
            cols++;
        }
    }
    return cols;
}

static const char *last_line_of(const char *prompt)
{
    const char *last = prompt;

    for (const char *s = prompt; *s; s++)
        if (*s == '\n' || *s == '\r')
            last = s + 1;
    return last;
}

static void put(struct editor *e, const char *s, size_t n)
{
    if (n)
        buf_put(&e->out, s, n);
}

static void flush(struct editor *e)
{
    if (e->out.len)
        write_all(2, e->out.s, e->out.len);
    buf_reset(&e->out);
}

static void bell(struct editor *e)
{
    put(e, "\a", 1);
}

static void keep_ahead(int c)
{
    if (nahead < sizeof ahead)
        ahead[nahead++] = (unsigned char)c;
}

static void unread(int c)
{
    if (nahead == sizeof ahead)
        nahead--;
    memmove(ahead + 1, ahead, nahead++);
    ahead[0] = (unsigned char)c;
}

// The next byte typed, waiting no longer than wait_ms unless that is -1.
static int next_byte(struct editor *e, int wait_ms)
{
    unsigned char c;

    if (nahead) {
        c = ahead[0];
        memmove(ahead, ahead + 1, --nahead);
        return c;
    }
    if (wait_ms >= 0) {
        struct pollfd p = { .fd = e->fd, .events = POLLIN };
        int n = poll(&p, 1, wait_ms);

        // the interrupt key is left for the read below to report
        if (n == 0 || (n < 0 && !sh.interrupted))
            return K_TIMEOUT;
    }

    ssize_t got = read_typed(e->fd, &c, 1);

    if (got == 1)
        return c;
    if (got == 0)
        return K_EOF;
    if (errno == EINTR)
        return sh.interrupted ? K_INTERRUPT : K_TRAP;
    return K_ERROR;
}

// The key whose sequence began with Escape; with alt set, one that Alt was held down for.
static int after_escape(struct editor *e, int alt)
{
    int kind = next_byte(e, SEQUENCE_MS);

    if (kind == K_TIMEOUT)
        return alt ? K_NONE : K_ESCAPE;
    if (kind < 0)
        return kind;
    if (kind == 0x1b && !alt) {
        // Alt with a key that sends a sequence of its own, such as Alt and Left
        int key = after_escape(e, 1);

        return key == K_LEFT ? K_WORD_LEFT : key == K_RIGHT ? K_WORD_RIGHT : key;
    }
    if (kind != '[' && kind != 'O') {
        // Alt with a key, which terminals send as Escape and the key
        switch (kind) {
        case 'b': return K_WORD_LEFT;
        case 'f': return K_WORD_RIGHT;
        case 'd': return K_KILL_WORD;
        case 0x7f:
        case '\b': return K_RUBOUT_WORD;
        }
        return K_NONE;
    }

    char params[16];
    size_t n = 0;
    int final;

    for (;;) {
        final = next_byte(e, SEQUENCE_MS);
        if (final < 0)
            return final == K_TIMEOUT ? K_NONE : final;
        if (final < 0x20 || final > 0x3f)
            break;
        if (n < sizeof params - 1)
            params[n++] = (char)final;
    }
    params[n] = 0;
    // the Linux console's F1 to F5 send a second [ and a letter
    if (kind == '[' && final == '[' && n == 0) {
        next_byte(e, SEQUENCE_MS);
        return K_NONE;
    }
    // Shift or Ctrl with an arrow moves by words
    int modified = strchr(params, ';') != NULL;

    switch (final) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return modified ? K_WORD_RIGHT : K_RIGHT;
    case 'D': return modified ? K_WORD_LEFT : K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    case 'R':
        if (kind == '[' && strchr(params, ';')) {
            e->answered = (size_t)atoi(strchr(params, ';') + 1);
            return K_WIDTH;
        }
        break;
    case '~':
        switch (atoi(params)) {
        case 1:
        case 7: return K_HOME;
        case 4:
        case 8: return K_END;
        case 3: return K_DELETE;
        }
    }
    return K_NONE;
}

// A key: a byte as it was typed, or one of the K_ values for the escape sequences that keys send.
static int read_key(struct editor *e)
{
    int c = next_byte(e, -1);

    return c == 0x1b ? after_escape(e, 0) : c;
}

// A character that begins with the byte given, with the rest of its bytes if it takes more than
// one, so that it is drawn whole. Returns how many bytes it has.
static size_t read_char(struct editor *e, int first, char c[4])
{
    size_t n = first >= 0xf0 ? 4 : first >= 0xe0 ? 3 : first >= 0xc0 ? 2 : 1;

    c[0] = (char)first;
    for (size_t i = 1; i < n; i++) {
        int more = next_byte(e, SEQUENCE_MS);

        if (more < 0 || !continuation(more)) {
            if (more >= 0)
                unread(more);
            return i;
        }
        c[i] = (char)more;
    }
    return n;
}

// Whether the terminal is one of the serial ports, whose width the kernel has no way to know.
static int is_serial(int fd)
{
    static const char *const ports[] = { "/dev/ttyS0", "/dev/ttyS1" };
    struct stat mine, port;

    if (fstat(fd, &mine) < 0 || !S_ISCHR(mine.st_mode))
        return 0;
    for (size_t i = 0; i < sizeof ports / sizeof ports[0]; i++)
        if (stat(ports[i], &port) == 0 && port.st_rdev == mine.st_rdev)
            return 1;
    return 0;
}

// Asks the terminal its width; 0 if it does not answer. What is typed meanwhile is kept for after.
static size_t ask_width(struct editor *e)
{
    unsigned value[2] = { 0, 0 };
    int state = 0, which = 0;

    write_all(2, WIDTH_QUESTION, sizeof WIDTH_QUESTION - 1);
    for (int bytes = 0; bytes < 64; bytes++) {
        struct pollfd p = { .fd = e->fd, .events = POLLIN };
        unsigned char c;

        if (poll(&p, 1, ANSWER_MS) <= 0 || read_typed(e->fd, &c, 1) != 1)
            break;
        if (state == 0) {
            if (c == 0x1b)
                state = 1;
            else
                keep_ahead(c);
        } else if (state == 1) {
            if (c == '[') {
                state = 2;
                value[0] = value[1] = 0;
                which = 0;
            } else {
                keep_ahead(0x1b);
                keep_ahead(c);
                state = 0;
            }
        } else if (c >= '0' && c <= '9') {
            value[which] = value[which] * 10 + (unsigned)(c - '0');
        } else if (c == ';') {
            which = 1;
        } else if (c == 'R' && which) {
            unanswered = 0;
            return value[1];
        } else {
            // a key's sequence that was typed meanwhile, which is dropped
            state = 0;
        }
    }
    unanswered++;
    return 0;
}

static size_t terminal_width(struct editor *e)
{
    struct winsize w;
    size_t cols = ioctl(e->fd, TIOCGWINSZ, &w) == 0 ? w.ws_col : 0;

    if (e->serial && unanswered < 3) {
        size_t answer = ask_width(e);

        if (answer)
            cols = answer;
    }
    return cols ? cols : 80;
}

static size_t column_of(const struct editor *e, size_t pos)
{
    return e->prompt_cols + width_of(e->text.s, pos);
}

// The byte of the text at which a column begins.
static size_t byte_at(const struct editor *e, size_t col)
{
    size_t i = 0;

    for (size_t c = e->prompt_cols; c < col && i < e->text.len; c++)
        for (i++; i < e->text.len && continuation(e->text.s[i]); i++)
            ;
    return i;
}

// Moves the terminal's cursor to a column that has been drawn, which is not the end of a full row.
static void move_to(struct editor *e, size_t to)
{
    size_t cols = e->cols;
    size_t row = e->pending ? e->at / cols - 1 : e->at / cols;
    size_t col = e->pending ? cols - 1 : e->at % cols;
    size_t to_row = to / cols, to_col = to % cols;

    if (to == e->at)
        return;
    if (to_row < row)
        buf_printf(&e->out, "\033[%uA", (unsigned)(row - to_row));
    else if (to_row > row)
        buf_printf(&e->out, "\033[%uB", (unsigned)(to_row - row));
    if (to_row == row && !e->pending && to_col > col)
        buf_printf(&e->out, "\033[%uC", (unsigned)(to_col - col));
    else if (to_row == row && !e->pending && to_col < col)
        buf_printf(&e->out, to_col + 1 == col ? "\b" : "\033[%uD", (unsigned)(col - to_col));
    else if (to_col)
        buf_printf(&e->out, "\r\033[%uC", (unsigned)to_col);
    else
        put(e, "\r", 1);
    e->at = to;
    e->pending = 0;
}

// Draws the text again from a column to its end, and the prompt's last line too if the column is
// in it, over what was there.
static void draw_from(struct editor *e, size_t from)
{
    size_t end = column_of(e, e->text.len);

    // A text that ends with a full row leaves the cursor waiting after its last column, which it
    // can only be put in by drawing that column; the row below may not be there to go to.
    if (from > 0 && from % e->cols == 0 && (from == e->drawn || from >= end))
        from--;
    if (from > e->drawn)
        from = e->drawn;
    if (from < e->prompt_cols)
        from = 0;
    move_to(e, from);
    put(e, "\033[J", 3);

    size_t start = 0;

    if (from == 0)
        put(e, e->last_line, strlen(e->last_line));
    else
        start = byte_at(e, from);
    put(e, e->text.s + start, e->text.len - start);
    e->drawn = end;
    e->at = end > from ? end : from;
    e->pending = end > from && end % e->cols == 0;
}

// Puts the terminal's cursor where the cursor is in the text.
static void place(struct editor *e)
{
    size_t to = column_of(e, e->pos);

    if (to == e->at)
        return;
    if (to == e->drawn && to > 0 && to % e->cols == 0)
        draw_from(e, to - 1);
    else
        move_to(e, to);
}

// Draws the whole prompt and the text, from the start of the line the cursor is on.
static void draw_all(struct editor *e)
{
    put(e, e->prompt, strlen(e->prompt));
    put(e, e->text.s, e->text.len);
    e->drawn = e->at = column_of(e, e->text.len);
    e->pending = e->at > 0 && e->at % e->cols == 0;
    place(e);
}

// Takes the terminal's cursor past the end of the text to the start of the next line.
static void end_line(struct editor *e)
{
    if (e->at != e->drawn) {
        if (e->drawn > 0 && e->drawn % e->cols == 0)
            draw_from(e, e->drawn - 1);
        else
            move_to(e, e->drawn);
    }
    put(e, "\n", 1);
    e->at = e->drawn = 0;
    e->pending = 0;
}

static void text_insert(struct buf *b, size_t at, const char *s, size_t n)
{
    if (!n)
        return;
    buf_put(b, s, n);
    memmove(b->s + at + n, b->s + at, b->len - n - at);
    memcpy(b->s + at, s, n);
}

static void text_remove(struct buf *b, size_t at, size_t n)
{
    memmove(b->s + at, b->s + at + n, b->len - at - n);
    b->len -= n;
    b->s[b->len] = 0;
}

static void insert(struct editor *e, const char *s, size_t n)
{
    int at_end = e->pos == e->text.len && e->at == e->drawn;
    size_t from = e->pos;

    text_insert(&e->text, e->pos, s, n);
    e->pos += n;
    if (at_end) {
        size_t end = column_of(e, e->text.len);

        put(e, s, n);
        if (end > e->drawn) {
            e->at = e->drawn = end;
            e->pending = end % e->cols == 0;
        }
        return;
    }
    draw_from(e, column_of(e, from));
    place(e);
}

// Removes the bytes from..to of the text, keeping them for Ctrl-Y if asked, and leaves the
// cursor where they were.
static void cut(struct editor *e, size_t from, size_t to, int keep)
{
    if (from >= to)
        return;
    if (keep) {
        buf_reset(&killed);
        buf_put(&killed, e->text.s + from, to - from);
    }
    text_remove(&e->text, from, to - from);
    e->pos = from;
    draw_from(e, column_of(e, from));
    place(e);
}

static size_t prev_char(const struct editor *e, size_t p)
{
    if (p == 0)
        return 0;
    for (p--; p > 0 && continuation(e->text.s[p]); p--)
        ;
    return p;
}

static size_t next_char(const struct editor *e, size_t p)
{
    if (p >= e->text.len)
        return e->text.len;
    for (p++; p < e->text.len && continuation(e->text.s[p]); p++)
        ;
    return p;
}

static int word_char(int c)
{
    return (unsigned char)c >= 0x80 || c == '_' || (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z');
}

static size_t word_left(const struct editor *e, size_t p)
{
    while (p > 0 && !word_char(e->text.s[p - 1]))
        p--;
    while (p > 0 && word_char(e->text.s[p - 1]))
        p--;
    return p;
}

static size_t word_right(const struct editor *e, size_t p)
{
    while (p < e->text.len && !word_char(e->text.s[p]))
        p++;
    while (p < e->text.len && word_char(e->text.s[p]))
        p++;
    return p;
}

// Where Ctrl-W cuts back to: the start of the word before the cursor, words being separated by
// spaces only.
static size_t blank_word_left(const struct editor *e, size_t p)
{
    while (p > 0 && (e->text.s[p - 1] == ' ' || e->text.s[p - 1] == '\t'))
        p--;
    while (p > 0 && e->text.s[p - 1] != ' ' && e->text.s[p - 1] != '\t')
        p--;
    return p;
}

static void set_text(struct editor *e, const char *s, size_t pos)
{
    buf_reset(&e->text);
    buf_puts(&e->text, s);
    e->pos = pos;
    draw_from(e, e->prompt_cols);
    place(e);
}

// Shows another line of the history; what was typed into the one shown is kept for coming back.
static void browse(struct editor *e, int to)
{
    if (to < 0 || to > e->count || to == e->shown) {
        bell(e);
        return;
    }
    free(e->changed[e->shown]);
    e->changed[e->shown] = xstrdup(e->text.s);
    e->shown = to;

    const char *s = e->changed[to] ? e->changed[to] : history_get(to);

    set_text(e, s ? s : "", strlen(s ? s : ""));
}

// The newest line of the history, no newer than from, that holds the text; -1 if there is none.
static int find_back(int from, const char *text, size_t *offset)
{
    for (int i = from; i >= 0; i--) {
        // a trap run while the line was typed may have cleared the history
        const char *line = history_get(i), *at = line && *text ? strstr(line, text) : NULL;

        if (at) {
            *offset = (size_t)(at - line);
            return i;
        }
    }
    return -1;
}

// Ctrl-R: the history is searched as the words to look for are typed, the newest line first, and
// Ctrl-R again finds the next older one. Ctrl-G or Escape gives up; any other key takes the line
// found and is then acted on as usual, so Enter runs it. Returns that key.
static int search(struct editor *e)
{
    struct buf query = { 0 }, prompt = { 0 };
    const char *last_line = e->last_line;
    size_t prompt_cols = e->prompt_cols, offset = 0;
    char *typed = xstrdup(e->text.s);
    size_t typed_pos = e->pos;
    int found = -1, failed = 0, key;

    free(e->changed[e->shown]);
    e->changed[e->shown] = xstrdup(e->text.s);
    buf_puts(&query, "");
    for (;;) {
        buf_reset(&prompt);
        buf_printf(&prompt, "(%sreverse-i-search)`%s': ", failed ? "failed " : "", query.s);
        e->last_line = prompt.s;
        e->prompt_cols = prompt_width(prompt.s);
        draw_from(e, 0);
        place(e);
        flush(e);

        key = read_key(e);
        int again = key == KEY_CTRL('R');

        if (key >= ' ' && key < 0x100 && key != 0x7f) {
            char c[4];

            buf_put(&query, c, read_char(e, key, c));
        } else if (key == 0x7f || key == '\b') {
            size_t n = query.len;

            while (n > 0 && continuation(query.s[--n]))
                ;
            query.len = n;
            query.s[n] = 0;
            found = -1;
        } else if (key == KEY_CTRL('G') || key == K_ESCAPE) {
            buf_reset(&e->text);
            buf_puts(&e->text, typed);
            e->pos = typed_pos;
            key = K_NONE;
            break;
        } else if (!again) {
            break;
        }

        int from = found < 0 ? e->shown - 1 : again ? found - 1 : found;
        int hit = find_back(from, query.s, &offset);

        failed = hit < 0 && query.len > 0;
        if (failed) {
            bell(e);
        } else if (hit >= 0) {
            found = hit;
            buf_reset(&e->text);
            buf_puts(&e->text, history_get(hit));
            e->pos = offset;
        }
    }
    if (found >= 0 && key != K_NONE)
        e->shown = found;
    e->last_line = last_line;
    e->prompt_cols = prompt_cols;
    draw_from(e, 0);
    place(e);
    free(typed);
    buf_free(&query);
    buf_free(&prompt);
    return key;
}

static void list(struct editor *e, const struct completion *c)
{
    size_t widest = 0;

    for (size_t i = 0; i < c->count; i++) {
        size_t w = width_of(c->names[i], strlen(c->names[i]));

        if (w > widest)
            widest = w;
    }
    widest += 2;

    size_t across = e->cols / widest ? e->cols / widest : 1;
    size_t rows = (c->count + across - 1) / across;

    end_line(e);
    if (c->count > LIST_ASK) {
        buf_printf(&e->out, "Display all %u possibilities? (y or n)", (unsigned)c->count);
        flush(e);

        int key = read_key(e);

        put(e, "\n", 1);
        if (key != 'y' && key != 'Y' && key != ' ') {
            draw_all(e);
            return;
        }
    }
    // sorted down each column, as ls does
    for (size_t r = 0; r < rows; r++) {
        for (size_t k = 0; k < across; k++) {
            size_t i = k * rows + r;

            if (i >= c->count)
                break;
            put(e, c->names[i], strlen(c->names[i]));
            if (i + rows < c->count)
                for (size_t w = width_of(c->names[i], strlen(c->names[i])); w < widest; w++)
                    put(e, " ", 1);
        }
        put(e, "\n", 1);
        flush(e);
    }
    draw_all(e);
}

// Tab: the word before the cursor is completed as far as what it could be agrees, and a second
// Tab that finds nothing more to add lists what it could be.
static void complete(struct editor *e)
{
    struct completion c;
    struct buf text = { 0 };

    completion_find(e->text.s, e->pos, &c);
    buf_puts(&text, "");
    if (c.count)
        completion_text(&c, &text);

    size_t had = e->pos - c.start;

    if (!c.count) {
        bell(e);
    } else if (text.len > had && memcmp(text.s, e->text.s + c.start, had) == 0) {
        e->pos = c.start + had;
        insert(e, text.s + had, text.len - had);
        if (c.count > 1) {
            bell(e);
            e->tabs = 1;
        }
    } else if (text.len != had || memcmp(text.s, e->text.s + c.start, had) != 0) {
        text_remove(&e->text, c.start, had);
        text_insert(&e->text, c.start, text.s, text.len);
        e->pos = c.start + text.len;
        draw_from(e, column_of(e, c.start));
        place(e);
        // as in bash, the next Tab lists what the word could be
        if (c.count > 1) {
            bell(e);
            e->tabs = 1;
        }
    } else if (c.count > 1) {
        if (e->tabs)
            list(e, &c);
        else
            bell(e);
        e->tabs = 1;
    }
    completion_free(&c);
    buf_free(&text);
}

int edit_line(int fd, const char *prompt, struct buf *line)
{
    struct termios saved, raw;
    struct editor e;
    int result = -1, err = 0;

    if (tcgetattr(fd, &saved) < 0)
        return -2;
    raw = saved;
    // The input flags are left alone, so that what is typed ahead of the editor has Enter as a
    // newline when a program reads it as lines.
    raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | IEXTEN);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &raw) < 0)
        return -2;

    history_load();
    memset(&e, 0, sizeof e);
    e.fd = fd;
    e.serial = is_serial(fd);
    e.prompt = prompt;
    e.last_line = last_line_of(prompt);
    e.prompt_cols = prompt_width(e.last_line);
    buf_puts(&e.text, "");
    e.count = e.shown = history_count();
    e.changed = xmalloc(((size_t)e.count + 1) * sizeof *e.changed);
    memset(e.changed, 0, ((size_t)e.count + 1) * sizeof *e.changed);
    e.cols = terminal_width(&e);
    draw_all(&e);
    flush(&e);

    for (;;) {
        int key = read_key(&e);

        if (key == KEY_CTRL('R'))
            key = search(&e);
        if (key != '\t')
            e.tabs = 0;
        switch (key) {
        case '\r':
        case '\n':
            end_line(&e);
            history_add(e.text.s);
            buf_put(line, e.text.s, e.text.len);
            buf_putc(line, '\n');
            result = 1;
            goto done;
        case K_EOF:
            result = 0;
            goto done;
        case K_INTERRUPT:
            e.pos = e.text.len;
            place(&e);
            put(&e, "^C", 2);
            err = EINTR;
            goto done;
        case K_ERROR:
            err = errno;
            goto done;
        case K_TRAP:
            end_line(&e);
            flush(&e);
            tcsetattr(fd, TCSANOW, &saved);
            traps_run();
            tcsetattr(fd, TCSANOW, &raw);
            draw_all(&e);
            break;
        case KEY_CTRL('D'):
            if (!e.text.len) {
                result = 0;
                goto done;
            }
            cut(&e, e.pos, next_char(&e, e.pos), 0);
            break;
        case K_DELETE:
            cut(&e, e.pos, next_char(&e, e.pos), 0);
            break;
        case K_WIDTH:
            unanswered = 0;
            if (e.answered && e.answered != e.cols) {
                int one_row = e.drawn < e.cols && e.drawn < e.answered;

                e.cols = e.answered;
                // a line drawn over more than one row at the wrong width is drawn again below
                if (!one_row) {
                    put(&e, "\r\n", 2);
                    e.at = e.drawn = 0;
                    e.pending = 0;
                    draw_all(&e);
                }
            }
            break;
        case 0x7f:
        case '\b':
            cut(&e, prev_char(&e, e.pos), e.pos, 0);
            break;
        case KEY_CTRL('A'):
        case K_HOME:
            e.pos = 0;
            place(&e);
            break;
        case KEY_CTRL('E'):
        case K_END:
            e.pos = e.text.len;
            place(&e);
            break;
        case KEY_CTRL('B'):
        case K_LEFT:
            e.pos = prev_char(&e, e.pos);
            place(&e);
            break;
        case KEY_CTRL('F'):
        case K_RIGHT:
            e.pos = next_char(&e, e.pos);
            place(&e);
            break;
        case K_WORD_LEFT:
            e.pos = word_left(&e, e.pos);
            place(&e);
            break;
        case K_WORD_RIGHT:
            e.pos = word_right(&e, e.pos);
            place(&e);
            break;
        case KEY_CTRL('K'):
            cut(&e, e.pos, e.text.len, 1);
            break;
        case KEY_CTRL('U'):
            cut(&e, 0, e.pos, 1);
            break;
        case KEY_CTRL('W'):
            cut(&e, blank_word_left(&e, e.pos), e.pos, 1);
            break;
        case K_KILL_WORD:
            cut(&e, e.pos, word_right(&e, e.pos), 1);
            break;
        case K_RUBOUT_WORD:
            cut(&e, word_left(&e, e.pos), e.pos, 1);
            break;
        case KEY_CTRL('Y'):
            if (killed.len)
                insert(&e, killed.s, killed.len);
            break;
        case KEY_CTRL('L'):
            e.cols = terminal_width(&e);
            put(&e, "\033[H\033[2J", 7);
            e.at = e.drawn = 0;
            e.pending = 0;
            draw_all(&e);
            break;
        case KEY_CTRL('P'):
        case K_UP:
            browse(&e, e.shown - 1);
            break;
        case KEY_CTRL('N'):
        case K_DOWN:
            browse(&e, e.shown + 1);
            break;
        case '\t':
            complete(&e);
            break;
        default:
            if (key >= ' ' && key < 0x100 && key != 0x7f) {
                char c[4];

                insert(&e, c, read_char(&e, key, c));
            }
            break;
        }
        flush(&e);
    }
done:
    flush(&e);
    tcsetattr(fd, TCSANOW, &saved);
    for (int i = 0; i <= e.count; i++)
        free(e.changed[i]);
    free(e.changed);
    buf_free(&e.text);
    buf_free(&e.out);
    errno = err;
    return result;
}
