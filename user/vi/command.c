// The commands of one or a few keys: moving about, changing text, and typing it in.

#include <ctype.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vi.h"

#define MOST_COUNT 9999999

struct movement {
    size_t to;
    bool lines;      // whole lines are meant, not the characters between the two places
    bool inclusive;  // the character at the far end is one of those meant
    bool keep_col;   // moves up or down, keeping to the column that was wanted
};

static struct {
    size_t count;
    int name;
    bool can;
} again;
// whether the command being run is one that . repeats
static bool repeatable;

char last_pattern[LINE_MAX_TYPED];
static bool last_forward = true;
static long last_offset;
static bool last_has_offset;

static int last_find, last_find_char[4];

static bool register_lines[27];
static int register_last = 26;

static int next_key(void)
{
    if (!keys_waiting())
        screen_refresh();
    return read_key();
}

// ---- places

size_t indent_end(size_t line)
{
    while (text_at(line) == ' ' || text_at(line) == '\t')
        line++;
    return line;
}

void set_cursor(size_t pos)
{
    cursor = pos < text_len ? pos : text_len - 1;
    want_col = cursor_column(cursor);
}

void cursor_onto_text(void)
{
    if (cursor >= text_len)
        cursor = text_len - 1;
    if (text_at(cursor) == '\n' && cursor > 0 && text_at(cursor - 1) != '\n')
        cursor = prev_char(cursor);
}

void remember_place(void)
{
    marks[MARK_CONTEXT] = cursor;
}

static bool empty_line(size_t line)
{
    return text_at(line) == '\n';
}

static bool is_line_start(size_t pos)
{
    return pos == 0 || text_at(pos - 1) == '\n';
}

// 0 for blanks and the end of a line, 1 for punctuation, 2 for what words are made of.
static int class_at(size_t pos, bool big)
{
    int c = text_at(pos);

    if (c < 0 || c == ' ' || c == '\t' || c == '\n')
        return 0;
    return big || c >= 0x80 || c == '_' || isalnum(c) ? 2 : 1;
}

static size_t word_forward(size_t pos, bool big)
{
    int class = class_at(pos, big);

    if (text_at(pos) == '\n') {
        pos++;
    } else {
        while (class && pos < text_len && class_at(pos, big) == class)
            pos++;
    }
    while (pos < text_len && !class_at(pos, big) && !(is_line_start(pos) && empty_line(pos)))
        pos++;
    return pos;
}

static size_t word_end_forward(size_t pos, bool big)
{
    int class;

    pos = next_char(pos);
    while (pos < text_len && !class_at(pos, big))
        pos++;
    class = class_at(pos, big);
    while (class && class_at(pos, big) == class)
        pos++;
    return pos < text_len ? prev_char(pos) : pos;
}

static size_t word_back(size_t pos, bool big)
{
    int class;

    do {
        if (!pos)
            return 0;
        pos--;
    } while (!class_at(pos, big) && !(is_line_start(pos) && empty_line(pos)));
    class = class_at(pos, big);
    while (class && pos > 0 && class_at(pos - 1, big) == class)
        pos--;
    return pos;
}

static bool closes_sentence(int c)
{
    return c == ')' || c == ']' || c == '"' || c == '\'';
}

static bool sentence_begins(size_t pos)
{
    size_t at = pos;

    if (!pos)
        return true;
    if (empty_line(pos) && is_line_start(pos))
        return !(pos >= 1 && is_line_start(pos - 1));
    if (!class_at(pos, true))
        return false;
    while (at > 0 && !class_at(at - 1, true)) {
        at--;
        if (is_line_start(at) && empty_line(at))
            return true;
    }
    if (at == pos)
        return false;
    if (!at)
        return true;
    while (at > 0 && closes_sentence(text_at(at - 1)))
        at--;
    return at > 0 && (text_at(at - 1) == '.' || text_at(at - 1) == '!' || text_at(at - 1) == '?');
}

// The bracket that goes with the first one on the line from pos on, or with the one at pos.
static size_t matching(size_t pos, bool look)
{
    static const char pairs[] = "()[]{}";
    const char *p = NULL;
    int depth = 0, other;
    bool forward;

    for (;; pos++) {
        int c = text_at(pos);

        if (c == '\n' || c < 0)
            return NOWHERE;
        if ((p = strchr(pairs, c)) != NULL && c)
            break;
        if (!look)
            return NOWHERE;
    }
    forward = (p - pairs) % 2 == 0;
    other = forward ? p[1] : p[-1];
    for (;;) {
        int c = text_at(pos);

        if (c == *p)
            depth++;
        else if (c == other && !--depth)
            return pos;
        if (forward ? ++pos >= text_len : pos-- == 0)
            return NOWHERE;
    }
}

// ---- searching

bool use_pattern(const char *pattern)
{
    const char *wrong;
    bool capitals = false;

    if (!*pattern)
        pattern = last_pattern;
    if (!*pattern) {
        complain("There is no pattern to use again");
        return false;
    }
    for (const char *p = pattern; *p; p++) {
        if (*p == '\\' && p[1])
            p++;
        else if (isupper((unsigned char)*p))
            capitals = true;
    }
    wrong = regex_compile(pattern, opt.ignorecase && !(opt.smartcase && capitals));
    if (wrong) {
        complain("%s", wrong);
        return false;
    }
    if (pattern != last_pattern) {
        strncpy(last_pattern, pattern, sizeof last_pattern - 1);
    }
    return true;
}

// The last match in a line that begins before a place.
static bool last_before(size_t line, size_t end, size_t before, size_t *found)
{
    struct match m;
    bool any = false;

    for (size_t from = line; from <= end && regex_find(line, end, from, &m) && m.from[0] < before; from = next_char(m.from[0])) {
        // the end of a line that has text is no place for the cursor
        if (m.from[0] < end || line == end) {
            *found = m.from[0];
            any = true;
        }
    }
    return any;
}

bool find_pattern(bool forward, size_t from, size_t *found)
{
    size_t home = line_start(from), line = home, at;
    bool wrapped = false;
    struct match m;

    for (;;) {
        size_t end = line_end(line);

        if (forward) {
            bool hit = false;

            at = line == home && !wrapped ? next_char(from) : line;
            while (at <= end && (hit = regex_find(line, end, at, &m)) && m.from[0] == end && line != end) {
                // likewise
                hit = false;
                break;
            }
            if (hit) {
                *found = m.from[0];
                break;
            }
        } else if (last_before(line, end, line == home && !wrapped ? from : NOWHERE, found)) {
            break;
        }
        if (regex_gave_up) {
            complain("The search took too long");
            return false;
        }
        if (wrapped && line == home) {
            complain("Not found: %s", last_pattern);
            return false;
        }
        if (forward ? line_next(line) >= text_len : line == 0) {
            if (!opt.wrapscan) {
                complain("Not found before the %s: %s", forward ? "end" : "start", last_pattern);
                return false;
            }
            wrapped = true;
            line = forward ? 0 : line_start(text_len - 1);
        } else {
            line = forward ? line_next(line) : line_start(line - 1);
        }
    }
    if (wrapped)
        say("Searched past the %s", forward ? "end" : "start");
    return true;
}

static bool search_again(bool forward, size_t count, size_t at, struct movement *m)
{

    if (!use_pattern(""))
        return false;
    // from the end of what was matched by lines, the next is looked for
    if (last_has_offset)
        at = forward ? line_end(cursor) : line_start(cursor);
    while (count--)
        if (!find_pattern(forward, at, &at))
            return false;
    if (last_has_offset) {
        long to = (long)line_number(at) + last_offset;

        at = line_at(to < 1 ? 1 : (size_t)to);
        m->lines = true;
        at = indent_end(at);
    }
    m->to = at;
    return true;
}

// Takes what was typed after / or ?, which may go on with a count of lines from the match.
static bool search_typed(bool forward, size_t count, struct movement *m)
{
    char line[LINE_MAX_TYPED] = "", *p;
    char mark[2] = { forward ? '/' : '?', 0 };

    if (!read_line(mark, line, sizeof line, KEEP_SEARCHES))
        return false;
    for (p = line; *p && *p != mark[0]; p++) {
        if (*p == '\\' && p[1]) {
            p++;
        } else if (*p == '[') {
            // the mark may be one of a set
            char *end = strchr(p + 1 + (p[1] == '^') + (p[1] == '^' ? p[2] == ']' : p[1] == ']'), ']');

            if (end)
                p = end;
        }
    }
    last_has_offset = false;
    if (*p) {
        *p++ = '\0';
        if (*p) {
            last_has_offset = true;
            last_offset = p[1] || isdigit((unsigned char)*p) ? atol(p) : *p == '-' ? -1 : 1;
        }
    }
    if (*line && !use_pattern(line))
        return false;
    last_forward = forward;
    return search_again(forward, count, cursor, m);
}

static bool search_word(bool forward, size_t count, struct movement *m)
{
    char pattern[LINE_MAX_TYPED];
    size_t from = cursor, to, n = 0, start;

    while (class_at(from, false) != 2)
        if (text_at(from++) == '\n')
            return false;
    while (from > 0 && class_at(from - 1, false) == 2)
        from--;
    start = from;
    for (to = from; class_at(to, false) == 2; to++)
        ;
    if (to - from > sizeof pattern - 5)
        return false;
    pattern[n++] = '\\';
    pattern[n++] = '<';
    for (; from < to; from++)
        pattern[n++] = (char)text_at(from);
    strcpy(pattern + n, "\\>");
    if (!use_pattern(pattern))
        return false;
    last_forward = forward;
    last_has_offset = false;
    return search_again(forward, count, start, m);
}

// ---- movements

static bool find_char(int how, size_t count, bool repeated, struct movement *m)
{
    bool forward = how == 'f' || how == 't', near = how == 't' || how == 'T';
    size_t pos = cursor, found = NOWHERE;

    // the next one would be the one that the cursor is already beside
    if (repeated && near && count == 1) {
        size_t beside = forward ? next_char(pos) : prev_char(pos);
        bool same = text_at(beside) != '\n';

        for (int i = 0; last_find_char[i] && same; i++)
            same = text_at(beside + (size_t)i) == last_find_char[i];
        if (same)
            pos = beside;
    }
    while (count) {
        bool same = true;

        if (forward) {
            pos = next_char(pos);
            if (pos >= text_len || text_at(pos) == '\n' || text_at(cursor) == '\n')
                return false;
        } else {
            if (is_line_start(pos))
                return false;
            pos = prev_char(pos);
        }
        for (int i = 0; i < 4 && last_find_char[i] && same; i++)
            same = text_at(pos + (size_t)i) == last_find_char[i];
        if (same) {
            found = pos;
            count--;
        }
    }
    m->to = near ? (forward ? prev_char(found) : next_char(found)) : found;
    m->inclusive = forward;
    return true;
}

// Takes a character typed as an argument, which may be several bytes.
static bool take_char(int *bytes)
{
    int c = next_key(), more;

    if (c == KEY_CTRL('V'))
        c = next_key();
    else if (c == ESC || c == KEY_CTRL('C'))
        return false;
    if (c >= KEY_UP)
        return false;
    memset(bytes, 0, 4 * sizeof *bytes);
    bytes[0] = c;
    more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc2 ? 1 : 0;
    for (int i = 1; i <= more; i++) {
        c = read_key();
        if ((c & ~0x3f) != 0x80) {
            keys_put_back(c);
            break;
        }
        bytes[i] = c;
    }
    return true;
}

static bool to_line(size_t number, struct movement *m)
{
    if (number < 1 || number > text_lines)
        return false;
    m->to = indent_end(line_at(number));
    if (text_at(m->to) == '\n' && !empty_line(line_start(m->to)))
        m->to = prev_char(m->to);
    m->lines = true;
    return true;
}

// From the lines that are up or down so many, the place in the column wanted.
static bool up_or_down(long by, struct movement *m)
{
    long now = (long)line_number(cursor), to = now + by;

    if (to < 1)
        to = 1;
    if (to > (long)text_lines)
        to = (long)text_lines;
    if (to == now)
        return false;
    m->to = pos_in_column(line_at((size_t)to), want_col, false);
    m->lines = m->keep_col = true;
    return true;
}

static bool to_mark(bool line, struct movement *m)
{
    int c = next_key(), n = c == '\'' || c == '`' ? MARK_CONTEXT : c >= 'a' && c <= 'z' ? c - 'a' : -1;

    if (n < 0) {
        if (c != ESC)
            complain("Marks are a to z");
        return false;
    }
    if (marks[n] == NOWHERE) {
        if (n == MARK_CONTEXT)
            marks[n] = 0;
        else {
            complain("Mark %c is not set", c);
            return false;
        }
    }
    m->to = marks[n] < text_len ? marks[n] : text_len - 1;
    if (line)
        return to_line(line_number(m->to), m);
    return true;
}

static bool to_paragraph(bool forward, size_t count, struct movement *m)
{
    size_t at = line_start(cursor);

    while (count--) {
        bool text = false;

        for (;;) {
            text |= !empty_line(at);
            if (forward ? line_next(at) >= text_len : at == 0) {
                if (count)
                    return false;
                if (!forward || empty_line(at)) {
                    m->to = at;
                    return m->to != cursor;
                }
                m->to = prev_char(line_end(at));
                m->inclusive = true;
                return true;
            }
            at = forward ? line_next(at) : line_start(at - 1);
            if (text && empty_line(at))
                break;
        }
    }
    m->to = at;
    return true;
}

static bool to_section(int first, int key, size_t count, int op, struct movement *m)
{
    bool forward = first == ']';
    int sought = first == key ? '{' : '}';
    size_t at = line_start(cursor);

    while (count--) {
        do {
            if (forward ? line_next(at) >= text_len : at == 0) {
                if (count)
                    return false;
                m->to = forward ? prev_char(text_len - 1) : 0;
                m->inclusive = forward;
                return true;
            }
            at = forward ? line_next(at) : line_start(at - 1);
        } while (text_at(at) != sought && text_at(at) != '\f' && !(op && forward && sought == '{' && text_at(at) == '}'));
    }
    if (op && forward && text_at(at) == '}' && line_next(at) < text_len)
        at = line_next(at);
    m->to = at;
    return true;
}

enum { NOT_ONE, WENT, COULD_NOT };

// Finds where a movement goes. For an operator some go further, or not as far.
static int movement(int c, size_t count, bool counted, int op, struct movement *m)
{
    size_t start = line_start(cursor), end = line_end(cursor), at = cursor;
    bool ok = true;

    memset(m, 0, sizeof *m);
    m->to = cursor;
    switch (c) {
    case 'h':
    case KEY_LEFT:
    case KEY_CTRL('H'):
    case 0x7f:
        for (size_t i = 0; i < count && at > 0; i++) {
            if (at == start) {
                if (c == 'h' || c == KEY_LEFT)
                    break;
                at = prev_char(at);
                start = line_start(at);
                if (at > start && !op)
                    at = prev_char(at);
            } else {
                at = prev_char(at);
            }
        }
        ok = at != cursor;
        m->to = at;
        break;
    case 'l':
    case KEY_RIGHT:
    case ' ':
        for (size_t i = 0; i < count; i++) {
            size_t next = text_at(at) == '\n' ? at : next_char(at);

            if (at == end || (next == end && !op)) {
                if (c != ' ' || end + 1 >= text_len)
                    break;
                next = end + 1;
                end = line_end(next);
            }
            at = next;
        }
        ok = at != cursor;
        m->to = at;
        break;
    case 'j':
    case KEY_DOWN:
    case KEY_CTRL('J'):
    case KEY_CTRL('N'): ok = up_or_down((long)count, m); break;
    case 'k':
    case KEY_UP:
    case KEY_CTRL('P'): ok = up_or_down(-(long)count, m); break;
    case '+':
    case '\r':
    case '-': {
        size_t line = line_number(cursor), left = c == '-' ? line - 1 : text_lines - line, by = count < left ? count : left;

        ok = left > 0 && to_line(c == '-' ? line - by : line + by, m);
        break;
    }
    case '_': {
        size_t line = line_number(cursor), left = text_lines - line;

        ok = (count == 1 || left) && to_line(line + (count - 1 < left ? count - 1 : left), m);
        break;
    }
    case '0':
    case KEY_HOME: m->to = start; break;
    case '^':
        m->to = indent_end(start);
        if (m->to == end && end > start)
            m->to = prev_char(end);
        break;
    case '$':
    case KEY_END:
        if (count > 1) {
            size_t number = line_number(cursor) + count - 1;

            if (number > text_lines && line_number(cursor) == text_lines)
                return COULD_NOT;
            end = line_end(line_at(number));
        }
        m->to = end > 0 && text_at(end - 1) != '\n' ? prev_char(end) : end;
        m->inclusive = true;
        break;
    case '|':
        m->to = pos_in_column(start, count - 1, false);
        break;
    case 'w':
    case 'W':
    case KEY_WORD_RIGHT: {
        bool big = c == 'W';

        if (op == 'c' && class_at(cursor, big)) {
            // changing a word leaves the space after it
            int class = class_at(at, big);

            while (class_at(at, big) == class)
                at++;
            at = prev_char(at);
            while (--count && word_end_forward(at, big) < text_len)
                at = word_end_forward(at, big);
            m->to = at;
            m->inclusive = true;
            break;
        }
        while (count--) {
            size_t next = word_forward(at, big);

            if (op && !count) {
                size_t stop = line_end(at);

                // the last word is not to take the end of its line with it
                if (next > stop && (at != stop || op == 'c'))
                    next = stop;
            }
            if (next >= text_len) {
                at = text_len - 1;
                break;
            }
            at = next;
        }
        m->to = !op && text_at(at) == '\n' && !is_line_start(at) ? prev_char(at) : at;
        ok = op || m->to != cursor;
        break;
    }
    case 'e':
    case 'E':
        while (count-- && ok) {
            size_t next = word_end_forward(at, c == 'E');

            if (next >= text_len) {
                next = text_len > 1 && text_at(text_len - 2) != '\n' ? prev_char(text_len - 1) : text_len - 1;
                ok = op || next != cursor;
                count = 0;
            }
            at = next;
        }
        m->to = at;
        m->inclusive = true;
        break;
    case 'b':
    case 'B':
    case KEY_WORD_LEFT:
        while (count-- && at > 0)
            at = word_back(at, c == 'B');
        ok = at != cursor;
        m->to = at;
        break;
    case 'f':
    case 'F':
    case 't':
    case 'T':
        if (!take_char(last_find_char))
            return COULD_NOT;
        last_find = c;
        ok = find_char(c, count, false, m);
        break;
    case ';':
    case ',':
        if (!last_find)
            return COULD_NOT;
        ok = find_char(c == ';' ? last_find : last_find ^ 0x20, count, true, m);
        break;
    case 'G': ok = to_line(counted && count < text_lines ? count : text_lines, m); break;
    case 'g':
        if (next_key() != 'g')
            return COULD_NOT;
        ok = to_line(counted ? (count < text_lines ? count : text_lines) : 1, m);
        break;
    case 'H':
    case 'M':
    case 'L': {
        int lines = screen_lines(), n = c == 'H' ? (int)count - 1 : c == 'M' ? (lines - 1) / 2 : lines - (int)count;

        ok = to_line(line_number(screen_line(n < 0 ? 0 : n >= lines ? lines - 1 : n)), m);
        break;
    }
    case '%':
        if (counted) {
            ok = count <= 100 && to_line((count * text_lines + 99) / 100, m);
            break;
        }
        m->to = matching(cursor, true);
        m->inclusive = true;
        ok = m->to != NOWHERE;
        break;
    case '(':
    case ')':
        while (count--) {
            if (c == '(' ? at == 0 : at + 1 >= text_len)
                break;
            do
                at = c == '(' ? at - 1 : at + 1;
            while (at > 0 && at + 1 < text_len && !sentence_begins(at));
        }
        ok = at != cursor;
        if (at + 1 >= text_len && at > 0 && text_at(at - 1) != '\n') {
            at = prev_char(at);
            m->inclusive = true;
        }
        m->to = at;
        break;
    case '{':
    case '}': ok = to_paragraph(c == '}', count, m); break;
    case '[':
    case ']': {
        int key = next_key();

        if (key != '[' && key != ']')
            return COULD_NOT;
        ok = to_section(c, key, count, op, m);
        break;
    }
    case '/':
    case '?': ok = search_typed(c == '/', count, m); break;
    case 'n':
    case 'N': ok = search_again(last_forward == (c == 'n'), count, cursor, m); break;
    case '*':
    case '#': ok = search_word(c == '*', count, m); break;
    case '\'':
    case '`': ok = to_mark(c == '\'', m); break;
    default: return NOT_ONE;
    }
    if (ok && c < KEY_UP && strchr("G%(){}[]/?nN*#'`HML", c) && !op)
        remember_place();
    return ok ? WENT : COULD_NOT;
}

// ---- registers

int register_named(int name)
{
    if (!name || name == '"')
        return register_last;
    name = tolower(name);
    return name >= 'a' && name <= 'z' ? name - 'a' : -1;
}

bool register_set(int name, size_t from, size_t to, bool lines)
{
    int r = name && name != '"' ? register_named(name) : 26, k = KEEP_REGISTER + r;
    bool add = isupper(name) && keep_len(k);

    if (!add)
        keep_cut(k, 0);
    if (add && lines != register_lines[r]) {
        size_t n = keep_len(k);

        // what is added to by lines becomes lines
        if (n && keep_data(k)[n - 1] != '\n' && !keep_add(k, "\n", 1))
            return false;
        if (!keep_add_text(k, from, to) || (!lines && !keep_add(k, "\n", 1)))
            return false;
        register_lines[r] = true;
    } else {
        if (!keep_add_text(k, from, to))
            return false;
        register_lines[r] = lines;
    }
    register_last = r;
    return true;
}

bool register_put(int name, bool before, bool as_lines, size_t count)
{
    int r = register_named(name), k = KEEP_REGISTER + r;
    size_t len = r < 0 ? 0 : keep_len(k), pos, total = len * count;
    bool lines, across;

    if (!len) {
        complain("Nothing in register %c", name ? name : '"');
        return false;
    }
    lines = register_lines[r];
    across = memchr(keep_data(k), '\n', len) != NULL;
    if (lines || as_lines) {
        forget_line();
        pos = before ? line_start(cursor) : line_next(cursor);
        if (!lines) {
            if (!text_insert(pos, "\n", 1))
                return false;
        }
    } else {
        pos = before || text_at(cursor) == '\n' ? cursor : next_char(cursor);
    }
    for (size_t i = 0; i < count; i++) {
        if (!text_insert_kept(pos, k, 0, len)) {
            complain("Not enough memory");
            return false;
        }
    }
    if (lines || as_lines)
        cursor = indent_end(pos);
    else
        cursor = across ? pos : prev_char(pos + total);
    cursor_onto_text();
    return true;
}

// ---- changes

void forget_line(void)
{
    marks[MARK_LINE] = NOWHERE;
}

// Keeps the cursor's line as it is before the first change to it, for U.
static void keep_line(void)
{
    size_t line = line_start(cursor);

    if (marks[MARK_LINE] == line)
        return;
    keep_cut(KEEP_LINE, 0);
    marks[MARK_LINE] = keep_add_text(KEEP_LINE, line, line_end(line)) ? line : NOWHERE;
}

static bool put_line_back(void)
{
    size_t line = marks[MARK_LINE], len = keep_len(KEEP_LINE), end;

    if (line == NOWHERE)
        return false;
    end = line_end(line);
    keep_cut(KEEP_WORK, 0);
    if (!keep_add_text(KEEP_WORK, line, end) || !text_delete(line, end) || !text_insert_kept(line, KEEP_LINE, 0, len))
        return false;
    keep_cut(KEEP_LINE, 0);
    // the other way round the next time
    for (size_t at = 0, n = keep_len(KEEP_WORK); at < n;) {
        char some[64];
        size_t part = n - at < sizeof some ? n - at : sizeof some;

        memcpy(some, keep_data(KEEP_WORK) + at, part);
        if (!keep_add(KEEP_LINE, some, part))
            break;
        at += part;
    }
    keep_cut(KEEP_WORK, 0);
    marks[MARK_LINE] = line;
    cursor = line;
    return true;
}

// What an indent of a width is written with, which has to have room for as many characters.
#define MOST_INDENT 240
static size_t make_indent(char *s, size_t wide)
{
    size_t n = 0;

    if (wide > MOST_INDENT)
        wide = MOST_INDENT;
    if (!opt.expandtab)
        for (; wide >= (size_t)opt.tabstop; wide -= (size_t)opt.tabstop)
            s[n++] = '\t';
    while (wide--)
        s[n++] = ' ';
    return n;
}

static size_t indent_width(size_t line)
{
    size_t wide = 0;

    for (int c; (c = text_at(line)) == ' ' || c == '\t'; line++)
        wide += c == ' ' ? 1 : (size_t)opt.tabstop - wide % (size_t)opt.tabstop;
    return wide;
}

static bool set_indent(size_t line, size_t wide)
{
    char s[MOST_INDENT];
    size_t n = make_indent(s, wide);

    return text_delete(line, indent_end(line)) && text_insert(line, s, n);
}

bool shift_lines(size_t from, size_t to, int by)
{
    marks[MARK_AT] = to;
    for (size_t line = from; line < marks[MARK_AT]; line = line_next(line)) {
        long wide = (long)indent_width(line) + by * opt.shiftwidth;

        if (!empty_line(line) && !set_indent(line, wide > 0 ? (size_t)wide : 0))
            return false;
    }
    return true;
}

bool join_lines(size_t at, size_t count, bool space)
{
    while (count--) {
        size_t end = line_end(at), next = end + 1, from = space ? indent_end(next) : next;
        int last = end > line_start(at) ? text_at(end - 1) : 0;
        bool merged = marks[MARK_NEXT] == next;

        if (next >= text_len || !text_delete(end, from))
            return false;
        if (merged)
            marks[MARK_NEXT] = line_next(end);
        cursor = end;
        if (space && last && last != ' ' && last != '\t' && text_at(end) != ')' && text_at(end) != '\n' && !text_insert(end, " ", 1))
            return false;
    }
    return true;
}

static void insert(size_t count, int how);

static void operate(int op, int name, size_t count, struct movement *m)
{
    size_t from = cursor < m->to ? cursor : m->to, to = cursor < m->to ? m->to : cursor;
    bool across;

    if (!m->lines) {
        if (m->inclusive) {
            if (text_at(to) != '\n')
                to = next_char(to);
        } else if (to > from && is_line_start(to)) {
            // up to the start of a line is up to the end of the one before
            to--;
            if (from <= indent_end(line_start(from)))
                m->lines = true;
        }
        across = line_start(from) != line_start(to);
        if (op == 'd' && across && !m->lines && m->inclusive && from <= indent_end(line_start(from)) && text_at(indent_end(to)) == '\n')
            m->lines = true;
    }
    if (m->lines) {
        from = line_start(from);
        to = line_next(to);
    }
    if (op == '!') {
        char line[LINE_MAX_TYPED] = "";

        if (read_line("!", line, sizeof line, KEEP_COMMANDS))
            ex_filter(line_start(from), m->lines ? to : line_next(to), line);
        return;
    }
    if (op == '<' || op == '>') {
        from = line_start(from);
        to = m->lines ? to : line_next(to);
        shift_lines(from, to, op == '>' ? 1 : -1);
        cursor = indent_end(from);
        cursor_onto_text();
        return;
    }
    if (!register_set(name, from, to, m->lines)) {
        if (op == 'y') {
            complain("Not enough memory to copy that much");
            return;
        }
        say("Too much to put back with p");
    }
    if (op == 'y') {
        size_t lines = 0;

        if (m->lines) {
            lines = line_number(to - 1) - line_number(from) + 1;
            // whole lines are copied without going to the start of them
            if (m->to < cursor)
                cursor = m->to;
        } else {
            cursor = from;
        }
        if (lines > 4)
            say("%u lines copied", (unsigned)lines);
        return;
    }
    if (op == 'c') {
        if (m->lines) {
            to--;
            if (opt.autoindent)
                from = indent_end(from) < to ? indent_end(from) : to;
        }
        if (!text_delete(from, to))
            return;
        cursor = from;
        insert(1, 0);
        return;
    }

    size_t had = text_lines;

    (void)count;
    if (!text_delete(from, to))
        return;
    if (m->lines) {
        forget_line();
        cursor = from < text_len ? from : line_start(text_len - 1);
        cursor = indent_end(cursor);
        if (had - text_lines > 4)
            say("%u lines deleted", (unsigned)(had - text_lines));
    } else {
        cursor = from;
    }
    cursor_onto_text();
}

static bool operator_typed(int op, int name, size_t count, bool counted)
{
    struct movement m;
    size_t second = 0;
    int c = next_key();

    if (c >= '1' && c <= '9') {
        while (c >= '0' && c <= '9') {
            if (second < MOST_COUNT)
                second = second * 10 + (size_t)(c - '0');
            c = next_key();
        }
        count *= second;
        counted = true;
    }
    if (c == ESC || c == KEY_CTRL('C'))
        return true;
    if (c == op) {
        if (count > 1 && line_number(cursor) == text_lines)
            return false;

        size_t last = line_number(cursor) + count - 1;

        memset(&m, 0, sizeof m);
        m.to = last == line_number(cursor) ? cursor : line_at(last);
        m.lines = true;
    } else if (movement(c, count, counted, op, &m) != WENT) {
        return false;
    }
    operate(op, name, count, &m);
    return true;
}

static bool delete_chars(int name, size_t count, bool before)
{
    size_t from = cursor, to = cursor;

    while (count-- && (before ? !is_line_start(from) : text_at(to) != '\n')) {
        if (before)
            from = prev_char(from);
        else
            to = next_char(to);
    }
    if (from == to)
        return false;
    register_set(name, from, to, false);
    if (!text_delete(from, to))
        return false;
    cursor = from;
    cursor_onto_text();
    return true;
}

static bool replace_chars(size_t count)
{
    int bytes[4];
    size_t to = cursor, n = 0;
    char s[4];

    if (!take_char(bytes))
        return true;
    for (size_t i = 0; i < count; i++) {
        if (text_at(to) == '\n')
            return false;
        to = next_char(to);
    }
    if (bytes[0] == '\r') {
        if (!text_delete(cursor, to) || !text_insert(cursor, "\n", 1))
            return false;
        cursor++;
        return true;
    }
    while (n < 4 && bytes[n]) {
        s[n] = (char)bytes[n];
        n++;
    }
    if (!n || !text_delete(cursor, to))
        return n != 0;
    to = cursor;
    for (size_t i = 0; i < count; i++) {
        if (!text_insert(to, s, n))
            return false;
        cursor = to;
        to += n;
    }
    return true;
}

static bool change_case(size_t count)
{
    if (text_at(cursor) == '\n')
        return false;
    while (count-- && text_at(cursor) != '\n') {
        size_t len, last;
        int c = char_at(cursor, &len);

        // the letters with accents that are two bytes have their case in the second
        if (c > 0 && ((c < 0x80 && isalpha(c)) || (c >= 0xc0 && c < 0xff && (c & ~0x20) != 0xd7 && c != 0xdf))) {
            last = cursor + len - 1;

            char other = (char)(text_at(last) ^ 0x20);

            if (!text_delete(last, last + 1) || !text_insert(last, &other, 1))
                return false;
        }
        cursor = next_char(cursor);
    }
    cursor_onto_text();
    return true;
}

// ---- typing text in

// where the blanks that were put at the start of the line for the user end, or NOWHERE
static size_t auto_end;

static bool open_line(bool above)
{
    size_t line = line_start(cursor), pos = above ? line : line_next(cursor), n = 0;
    char s[MOST_INDENT + 1];

    forget_line();
    if (opt.autoindent)
        n = make_indent(s, indent_width(line));
    s[n] = '\n';
    if (!text_insert(pos, s, n + 1))
        return false;
    cursor = pos + n;
    auto_end = n ? cursor : NOWHERE;
    return true;
}

// Takes out blanks put in for the user, if nothing was typed after them.
static void drop_auto(void)
{
    size_t line = line_start(cursor);

    if (auto_end != NOWHERE && auto_end == cursor && text_at(cursor) == '\n' && indent_end(line) == cursor) {
        text_delete(line, cursor);
        cursor = line;
    }
    auto_end = NOWHERE;
}

static bool typed_newline(void)
{
    size_t line = line_start(cursor), n = 0;
    char s[MOST_INDENT + 1] = "\n";

    if (opt.autoindent) {
        size_t blanks = indent_end(line), wide = indent_width(line);

        if (cursor < blanks)
            wide = column_of(cursor);
        n = make_indent(s + 1, wide);
        drop_auto();
        // those after the cursor would come on top of the new line's
        if (!text_delete(cursor, indent_end(cursor)))
            return false;
    }
    if (!text_insert(cursor, s, n + 1))
        return false;
    cursor += n + 1;
    auto_end = n ? cursor : NOWHERE;
    return true;
}

// Puts back what R wrote over, going to the left.
static void unreplace(void)
{
    size_t len = keep_len(KEEP_REPLACED), n, from = prev_char(cursor);

    if (!cursor)
        return;
    if (!len) {
        cursor = from;
        return;
    }
    n = (unsigned char)keep_data(KEEP_REPLACED)[len - 1];
    if (!text_delete(from, cursor))
        return;
    text_insert_kept(from, KEEP_REPLACED, len - 1 - n, n);
    keep_cut(KEEP_REPLACED, len - 1 - n);
    cursor = from;
}

static bool typed_char(int c)
{
    char s[MOST_INDENT];
    size_t n = 1;

    s[0] = (char)c;
    if (mode == MODE_REPLACE && (c & 0xc0) != 0x80) {
        size_t to = text_at(cursor) == '\n' ? cursor : next_char(cursor);
        char old = (char)(to - cursor);

        if (!keep_add_text(KEEP_REPLACED, cursor, to) || !keep_add(KEEP_REPLACED, &old, 1) || !text_delete(cursor, to))
            return false;
    } else if (c == '\t' && opt.expandtab && mode == MODE_INSERT) {
        n = (size_t)opt.tabstop - column_of(cursor) % (size_t)opt.tabstop;
        memset(s, ' ', n);
    }
    if (!text_insert(cursor, s, n))
        return false;
    cursor += n;
    return true;
}

static void rub_out(int c)
{
    size_t line = line_start(cursor), to = cursor;

    if (!cursor)
        return;
    if (cursor == line) {
        cursor--;
    } else if (c == KEY_CTRL('W')) {
        size_t began = marks[MARK_INSERT];

        cursor = word_back(cursor, false);
        // what was there before the typing began goes with the next one
        if (began != NOWHERE && began > cursor && began < to)
            cursor = began;
        if (cursor < line)
            cursor = line;
    } else if (c == KEY_CTRL('U')) {
        size_t began = marks[MARK_INSERT];

        cursor = began != NOWHERE && began >= line && began < cursor ? began : line;
    } else {
        cursor = prev_char(cursor);
    }
    if (!text_delete(cursor, to))
        cursor = to;
}

// Goes where an arrow says while text is typed; what is typed then is a change apart.
static void move_typing(int c)
{
    struct movement m;

    if (c == KEY_PAGE_UP || c == KEY_PAGE_DOWN) {
        scroll_lines(c == KEY_PAGE_DOWN ? rows - 2 : -(rows - 2));
    } else if (c == KEY_RIGHT) {
        if (text_at(cursor) != '\n')
            cursor = next_char(cursor);
    } else if (c == KEY_END) {
        cursor = line_end(cursor);
    } else if (c == KEY_UP || c == KEY_DOWN) {
        size_t line = line_start(cursor), to = c == KEY_UP ? (line ? line_start(line - 1) : line) : line_next(line);

        if (to < text_len && to != line)
            cursor = pos_in_column(to, want_col, true);
    } else if (movement(c, 1, false, 0, &m) == WENT) {
        cursor = m.to;
    }
    if (c != KEY_UP && c != KEY_DOWN && c != KEY_PAGE_UP && c != KEY_PAGE_DOWN)
        want_col = c == KEY_END ? COL_END : column_of(cursor);
    undo_group(cursor);
    keep_cut(KEEP_REPLACED, 0);
    marks[MARK_INSERT] = cursor;
}

// Takes text until Esc. How is o if each repetition is to have a line, or R to write over text.
static void insert(size_t count, int how)
{
    int k;
    size_t from, at;
    bool ok = true, repeated = false;

    keys_place(&k, &from);
    undo_from(cursor);
    mode = how == 'R' ? MODE_REPLACE : MODE_INSERT;
    keep_cut(KEEP_REPLACED, 0);
    marks[MARK_INSERT] = cursor;
    want_col = column_of(cursor);
    while (ok) {
        int c, now;

        keys_place(&now, &at);
        c = next_key();
        if (c >= KEY_UP && c != KEY_DELETE && c != KEY_INSERT) {
            drop_auto();
            move_typing(c);
            count = 1;
            continue;
        }
        switch (c) {
        case ESC:
        case KEY_CTRL('C'):
            drop_auto();
            if (count > 1 && c == ESC) {
                count--;
                if (!repeated) {
                    // up to this Esc and with it
                    repeated = keys_repeat(k, from, at + 1, (unsigned)count);
                    if (!repeated)
                        count = 1;
                }
                if (repeated) {
                    if (how == 'o')
                        ok = open_line(false);
                    continue;
                }
            }
            goto out;
        case '\r':
        case '\n':
            ok = typed_newline();
            if (mode == MODE_REPLACE)
                keep_add(KEEP_REPLACED, "", 1);
            break;
        case '\b':
        case 0x7f:
        case KEY_CTRL('W'):
        case KEY_CTRL('U'):
            if (mode == MODE_REPLACE)
                unreplace();
            else
                rub_out(c);
            break;
        case KEY_DELETE:
            ok = text_at(cursor) == '\n' && cursor + 1 >= text_len ? true : text_delete(cursor, next_char(cursor));
            break;
        case KEY_INSERT: mode = mode == MODE_INSERT ? MODE_REPLACE : MODE_INSERT; break;
        case KEY_CTRL('T'):
        case KEY_CTRL('D'): {
            size_t line = line_start(cursor), after = line_end(line) - cursor;
            long wide = (long)indent_width(line) + (c == KEY_CTRL('T') ? opt.shiftwidth : -opt.shiftwidth);

            wide -= wide % opt.shiftwidth;
            ok = set_indent(line, wide > 0 ? (size_t)wide : 0);
            cursor = line_end(line) - after;
            if (cursor < line)
                cursor = line;
            if (auto_end != NOWHERE)
                auto_end = cursor;
            break;
        }
        case KEY_CTRL('V'):
            c = next_key();
            if (c < KEY_UP && c) {
                if (c == '\t') {
                    ok = text_insert(cursor, "\t", 1);
                    cursor += ok;
                } else {
                    ok = typed_char(c);
                }
            }
            break;
        case 0: break;
        default:
            ok = typed_char(c);
            if (ok && opt.showmatch && !keys_repeating() && (c == ')' || c == ']' || c == '}')) {
                size_t open = matching(cursor - 1, false);

                if (open == NOWHERE)
                    beep();
                else
                    screen_match(open);
            }
        }
        want_col = column_of(cursor);
    }
    complain("Not enough memory");
out:
    if (cursor > line_start(cursor))
        cursor = prev_char(cursor);
    mode = MODE_COMMAND;
    keep_cut(KEEP_REPLACED, 0);
    marks[MARK_INSERT] = NOWHERE;
    want_col = cursor_column(cursor);
}

// ---- commands

static bool scroll_half(bool down, size_t count, bool counted)
{
    static size_t half;
    size_t line = line_number(cursor), n;

    if (counted)
        half = count;
    n = half ? half : (size_t)(rows / 2 ? rows / 2 : 1);
    if (down ? line == text_lines : line == 1)
        return false;
    scroll_lines(down ? (long)n : -(long)n);
    line = down ? line + n : line > n ? line - n : 1;
    cursor = indent_end(line_at(line));
    cursor_onto_text();
    return true;
}

static bool scroll_screen(bool down, size_t count)
{
    while (count--) {
        int lines = screen_lines();

        if (down) {
            size_t to = screen_line(lines > 2 ? lines - 2 : lines - 1);

            if (line_next(to) >= text_len && to == marks[MARK_TOP])
                return false;
            if (to == marks[MARK_TOP])
                to = line_next(to);
            cursor = to;
            scroll_cursor_to(0);
        } else {
            if (!marks[MARK_TOP])
                return false;
            cursor = screen_line(lines > 2 ? 1 : 0);
            if (cursor == marks[MARK_TOP])
                cursor = line_start(cursor - 1);
            scroll_cursor_to(-2);
        }
    }
    cursor = indent_end(line_start(cursor));
    cursor_onto_text();
    return true;
}

static void suspend(void)
{
    screen_stop();
    kill(0, SIGSTOP);
    screen_resume();
}

static bool do_command(int c, int name, size_t count, bool counted)
{
    struct movement m;

    if (!counted)
        count = 1;
    undo_group(cursor);
    if (c > ' ' && c < 0x7f && strchr("dcxXsSDCpPJrR~iaAI<>&!", c)) {
        keep_line();
        repeatable = true;
    }
    auto_end = NOWHERE;
    switch (movement(c, count, counted, 0, &m)) {
    case WENT:
        cursor = m.to;
        cursor_onto_text();
        if (c == '$' || c == KEY_END)
            want_col = COL_END;
        else if (!m.keep_col)
            want_col = cursor_column(cursor);
        return true;
    case COULD_NOT: return false;
    }

    size_t was = cursor;
    bool ok = true;

    switch (c) {
    case 'd':
    case 'c':
    case 'y':
    case '<':
    case '>':
    case '!': ok = operator_typed(c, name, count, counted); break;
    case 'D':
    case 'C':
        if (text_at(cursor) == '\n' && count == 1) {
            if (c == 'C')
                insert(1, 0);
            break;
        }
        ok = movement('$', count, counted, c == 'D' ? 'd' : 'c', &m) == WENT;
        if (ok)
            operate(c == 'D' ? 'd' : 'c', name, 1, &m);
        break;
    case 'Y':
    case 'S': {
        if (count > 1 && line_number(cursor) == text_lines)
            return false;

        size_t last = line_number(cursor) + count - 1;

        memset(&m, 0, sizeof m);
        m.to = last == line_number(cursor) ? cursor : line_at(last);
        m.lines = true;
        operate(c == 'Y' ? 'y' : 'c', name, count, &m);
        break;
    }
    case 'x':
    case KEY_DELETE: ok = delete_chars(name, count, false); break;
    case 'X': ok = delete_chars(name, count, true); break;
    case 's':
        // with nothing under the cursor it is still a way to begin typing
        if (text_at(cursor) != '\n') {
            size_t end = line_end(cursor);

            ok = delete_chars(name, count, false);
            if (ok && was >= line_end(cursor) && end > was)
                cursor = line_end(cursor);
        }
        if (ok)
            insert(1, 0);
        break;
    case 'p':
    case 'P': ok = register_put(name, c == 'P', false, count); break;
    case 'J': {
        size_t left = text_lines - line_number(cursor), n = count > 2 ? count - 1 : 1;

        ok = left > 0;
        if (ok)
            join_lines(cursor, n < left ? n : left, true);
        cursor_onto_text();
        break;
    }
    case 'r': ok = replace_chars(count); break;
    case '~': ok = change_case(count); break;
    case 'i':
    case KEY_INSERT: insert(count, 0); break;
    case 'I':
        cursor = indent_end(line_start(cursor));
        insert(count, 0);
        break;
    case 'a':
        if (text_at(cursor) != '\n')
            cursor = next_char(cursor);
        insert(count, 0);
        break;
    case 'A':
        cursor = line_end(cursor);
        insert(count, 0);
        break;
    case 'R': insert(count, 'R'); break;
    case 'o':
    case 'O':
        repeatable = true;
        ok = open_line(c == 'O');
        if (ok)
            insert(count, 'o');
        break;
    case '&': ok = ex_repeat_substitute(); break;
    case 'u':
    case KEY_CTRL('R'):
        for (size_t i = 0; i < count; i++) {
            if (!undo_step(c != 'u', &cursor)) {
                if (i)
                    break;
                say(c != 'u' ? "Nothing to do again" : undo_lost ? "There was no memory to undo more" : "Nothing more to undo");
                return false;
            }
        }
        forget_line();
        cursor_onto_text();
        break;
    case 'U': ok = put_line_back(); break;
    case 'm': {
        int to = next_key();

        ok = (to >= 'a' && to <= 'z') || to == '\'' || to == '`';
        if (ok)
            marks[to >= 'a' && to <= 'z' ? to - 'a' : MARK_CONTEXT] = cursor;
        break;
    }
    case 'z': {
        int how = next_key();

        if (counted) {
            cursor = indent_end(line_at(count));
            cursor_onto_text();
        }
        if (how == '\r' || how == 't')
            scroll_cursor_to(0);
        else if (how == '.' || how == 'z')
            scroll_cursor_to(-1);
        else if (how == '-' || how == 'b')
            scroll_cursor_to(-2);
        else
            ok = false;
        break;
    }
    case KEY_CTRL('E'):
    case KEY_CTRL('Y'):
        // the column stays that of before, though the cursor may have to go to another line
        ok = scroll_lines(c == KEY_CTRL('E') ? (long)count : -(long)count);
        return ok;
    case KEY_CTRL('D'):
    case KEY_CTRL('U'): ok = scroll_half(c == KEY_CTRL('D'), count, counted); break;
    case KEY_CTRL('F'):
    case KEY_PAGE_DOWN: ok = scroll_screen(true, count); break;
    case KEY_CTRL('B'):
    case KEY_PAGE_UP: ok = scroll_screen(false, count); break;
    case KEY_CTRL('G'): ex_status(); break;
    case KEY_CTRL('L'): screen_redraw(); break;
    case KEY_CTRL('Z'): suspend(); break;
    case KEY_CTRL('^'): ex_other_file(); break;
    case ':': {
        char start[32] = "";

        if (counted)
            snprintf(start, sizeof start, count > 1 ? ".,.+%u" : ".", (unsigned)count - 1);
        ex_prompt(start);
        break;
    }
    case 'Z': {
        int next = next_key();

        if (next == 'Z')
            ex_write_quit();
        else if (next == 'Q')
            finished = true;
        else
            ok = next == ESC;
        break;
    }
    case ESC:
    case KEY_CTRL('C'): return true;
    default: ok = false;
    }
    if (cursor != was || c != 'y')
        want_col = cursor_column(cursor);
    return ok;
}

void command_run(void)
{
    size_t count = 0;
    bool counted = false;
    int name = 0, c;

    keys_keep = false;
    c = next_key();
    say("%s", "");
    failed = false;
    for (;;) {
        if (c == '"') {
            name = next_key();
            if (name != '"' && register_named(name) < 0) {
                beep();
                return;
            }
        } else if ((c >= '1' && c <= '9') || (c == '0' && counted)) {
            count = count * 10 + (size_t)(c - '0');
            if (count > MOST_COUNT)
                count = MOST_COUNT;
            counted = true;
        } else {
            break;
        }
        c = next_key();
    }
    repeatable = false;
    if (c == '.') {
        if (!again.can) {
            beep();
            return;
        }
        if (counted)
            again.count = count;
        if (name)
            again.name = name;

        int k = KEEP_KEYS + !keys_kept;

        keys_repeat(k, 0, keep_len(k), 1);
        if (!do_command(read_key(), again.name, again.count, again.count > 0))
            beep();
        keys_stop();
        return;
    }

    char first[2] = { (char)0xff, (char)(c - KEY_UP) };

    if (c < KEY_UP)
        first[0] = (char)c;
    keep_cut(KEEP_KEYS + keys_kept, 0);
    keys_keep = keep_add(KEEP_KEYS + keys_kept, first, c < KEY_UP ? 1 : 2);
    if (!do_command(c, name, count, counted)) {
        beep();
        keys_stop();
    } else if (repeatable && keys_keep) {
        again.count = counted ? count : 0;
        again.name = name;
        again.can = true;
        keys_kept = !keys_kept;
    }
    keys_keep = false;
}
