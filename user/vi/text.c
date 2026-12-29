// The text being edited, and what is kept beside it: registers, undo and the keys to repeat.
//
// All of it is in one block. The text is in two parts with the free space between them, at the
// place of the last change, so typing moves nothing. What is kept lies after the text:
//
//   | text up to the gap | gap: all that is free | the rest of the text | what is kept |

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vi.h"

size_t text_len, text_lines;
bool text_none, text_changed, undo_lost;
size_t marks[MARKS];

static char *block;
static size_t block_size;
static size_t gap_at;
static size_t kept_at;  // where what is kept begins

static struct {
    size_t len, room;
} kept[KEPT];

// a line whose number is known, from which others are counted
static size_t known_pos, known_line;

static bool recording;
// the file had nothing in it
static bool began_with_none;
static bool group_begins;
static size_t group_cursor;

static size_t gap(void)
{
    return kept_at - text_len;
}

size_t text_room(void)
{
    size_t room = gap();

    for (int k = 0; k < KEPT; k++)
        room += kept[k].room - (k == KEEP_UNDO || k == KEEP_REDO ? 0 : kept[k].len);
    return room;
}

// ---- what is kept

static size_t keep_offset(int k)
{
    size_t at = kept_at;

    for (int i = 0; i < k; i++)
        at += kept[i].room;
    return at;
}

size_t keep_len(int k)
{
    return kept[k].len;
}

char *keep_data(int k)
{
    return block + keep_offset(k);
}

static void keep_resize(int k, size_t room)
{
    size_t tail = text_len - gap_at, end = keep_offset(k) + kept[k].len;
    size_t from = kept_at - tail;

    if (room > kept[k].room) {
        memmove(block + from - (room - kept[k].room), block + from, end - from);
        kept_at -= room - kept[k].room;
    } else {
        memmove(block + from + (kept[k].room - room), block + from, end - from);
        kept_at += kept[k].room - room;
    }
    kept[k].room = room;
}

static void squeeze(void)
{
    for (int k = 0; k < KEPT; k++)
        if (kept[k].room > kept[k].len)
            keep_resize(k, kept[k].len);
}

struct record {
    uint32_t pos;
    uint32_t len;     // its top bits say what was done
    uint32_t cursor;  // before the command
};
#define DELETED 0x80000000u  // the text is before the record
#define BEGINS 0x40000000u   // the first of a command's
#define LENGTH 0x3fffffffu

static struct record record_before(int k, size_t end)
{
    struct record r;

    memcpy(&r, keep_data(k) + end - sizeof r, sizeof r);
    return r;
}

// Gives up the older changes, about half of them, but never those of the present command.
static bool forget_changes(void)
{
    size_t end = kept[KEEP_UNDO].len;
    // where the present command's begin, once that is known
    size_t limit = group_begins ? end : 0, cut = limit;

    if (kept[KEEP_REDO].len) {
        kept[KEEP_REDO].len = 0;
        return true;
    }
    while (end > 0) {
        struct record r = record_before(KEEP_UNDO, end);

        end -= sizeof r + (r.len & DELETED ? r.len & LENGTH : 0);
        if (!(r.len & BEGINS))
            continue;
        if (!limit)
            limit = cut = end;
        else if (end >= limit / 2 && end)
            cut = end;
        else
            break;
    }
    if (!cut)
        return false;
    memmove(keep_data(KEEP_UNDO), keep_data(KEEP_UNDO) + cut, kept[KEEP_UNDO].len - cut);
    kept[KEEP_UNDO].len -= cut;
    undo_lost = true;
    return true;
}

// Has at least n bytes free in the gap.
static bool make_room(size_t n)
{
    if (gap() >= n)
        return true;
    squeeze();
    while (gap() < n) {
        if (!forget_changes()) {
            errno = ENOMEM;
            return false;
        }
        squeeze();
    }
    return true;
}

static bool keep_room(int k, size_t more)
{
    size_t need = kept[k].len + more, extra = need / 8 + 64;

    if (need <= kept[k].room)
        return true;
    if (gap() >= need + extra - kept[k].room) {
        keep_resize(k, need + extra);
        return true;
    }
    // making room may take from what is being added to, if that is the record of changes
    while (gap() + kept[k].room < kept[k].len + more)
        if (!make_room(kept[k].len + more - kept[k].room))
            return false;
    if (kept[k].room < kept[k].len + more)
        keep_resize(k, kept[k].len + more);
    return true;
}

bool keep_add(int k, const char *s, size_t n)
{
    if (!keep_room(k, n))
        return false;
    memcpy(keep_data(k) + kept[k].len, s, n);
    kept[k].len += n;
    return true;
}

bool keep_add_text(int k, size_t from, size_t to)
{
    if (!keep_room(k, to - from))
        return false;
    while (from < to) {
        size_t n;
        const char *s = text_from(from, &n);

        if (n > to - from)
            n = to - from;
        memcpy(keep_data(k) + kept[k].len, s, n);
        kept[k].len += n;
        from += n;
    }
    return true;
}

void keep_cut(int k, size_t len)
{
    kept[k].len = len;
    if (kept[k].room > len + 4096)
        keep_resize(k, len);
}

// ---- the text

bool text_start(void)
{
#ifdef __pimix__
    char here;

    // nearly all that the process has; the rest is for the stack, and what the C library takes
    block_size = (size_t)(&here - (char *)sbrk(0));
    size_t rest = 10 * 1024 + block_size / 32;
    if (block_size < rest + 4096)
        return false;
    block_size -= rest;
    regex_deepest = (int)((rest - 7 * 1024) / 72);
#else
    const char *size = getenv("VI_MEMORY");

    block_size = size ? (size_t)atol(size) : 1024 * 1024;
#endif
    block = malloc(block_size);
    if (!block)
        return false;
    kept_at = block_size;
    text_reset();
    return true;
}

void text_reset(void)
{
    kept[KEEP_UNDO].len = kept[KEEP_REDO].len = kept[KEEP_LINE].len = 0;
    text_len = gap_at = 0;
    squeeze();
    block[0] = '\n';
    text_len = gap_at = 1;
    text_lines = 1;
    text_none = began_with_none = true;
    recording = text_changed = undo_lost = false;
    known_pos = 0;
    known_line = 1;
    for (int m = 0; m < MARKS; m++)
        marks[m] = NOWHERE;
    marks[MARK_TOP] = 0;
}

int text_at(size_t pos)
{
    if (pos >= text_len)
        return -1;
    return (unsigned char)block[pos < gap_at ? pos : pos + gap()];
}

const char *text_from(size_t pos, size_t *n)
{
    if (pos < gap_at) {
        *n = gap_at - pos;
        return block + pos;
    }
    *n = text_len - pos;
    return block + pos + gap();
}

const char *text_before(size_t pos, size_t *n)
{
    if (pos <= gap_at) {
        *n = pos;
        return block;
    }
    *n = pos - gap_at;
    return block + gap_at + gap();
}

static void move_gap(size_t pos)
{
    size_t g = gap();

    if (pos < gap_at)
        memmove(block + pos + g, block + pos, gap_at - pos);
    else
        memmove(block + gap_at, block + gap_at + g, pos - gap_at);
    gap_at = pos;
}

static size_t newlines(const char *s, size_t n)
{
    size_t count = 0;
    const char *end = s + n;

    while (s < end && (s = memchr(s, '\n', (size_t)(end - s))) != NULL) {
        count++;
        s++;
    }
    return count;
}

static size_t newlines_in(size_t from, size_t to)
{
    size_t count = 0;

    while (from < to) {
        size_t n;
        const char *s = text_from(from, &n);

        if (n > to - from)
            n = to - from;
        count += newlines(s, n);
        from += n;
    }
    return count;
}

// Adds to a record of changes that len bytes at pos were put in, or are to be taken out.
static bool record(int k, size_t pos, size_t len, bool deleted, bool begins, size_t at)
{
    struct record r = { (uint32_t)pos, (uint32_t)len, (uint32_t)at };

    if (deleted) {
        if (!keep_room(k, len + sizeof r))
            return false;
        keep_add_text(k, pos, pos + len);
        r.len |= DELETED;
    }
    if (begins)
        r.len |= BEGINS;
    return keep_add(k, (char *)&r, sizeof r);
}

// Adds to the last record what was typed after it, or takes from it what was rubbed out again.
static bool amend(size_t pos, size_t len, bool deleted)
{
    if (group_begins || kept[KEEP_UNDO].len < sizeof(struct record))
        return false;

    char *last = keep_data(KEEP_UNDO) + kept[KEEP_UNDO].len - sizeof(struct record);
    struct record r;

    memcpy(&r, last, sizeof r);
    if (r.len & DELETED)
        return false;

    size_t has = r.len & LENGTH;

    if (!deleted && pos == r.pos + has)
        r.len += (uint32_t)len;
    else if (deleted && pos >= r.pos && pos + len == r.pos + has && len < has)
        r.len -= (uint32_t)len;
    else
        return false;
    memcpy(last, &r, sizeof r);
    return true;
}

static bool keep_undo(size_t pos, size_t len, bool deleted)
{
    if (!recording)
        return true;
    kept[KEEP_REDO].len = 0;
    if (amend(pos, len, deleted))
        return true;
    if (!record(KEEP_UNDO, pos, len, deleted, group_begins, group_cursor))
        return false;
    group_begins = false;
    return true;
}

static void inserted(size_t pos, size_t n)
{
    size_t lines = newlines_in(pos, pos + n);

    text_lines += lines;
    if (pos < known_pos) {
        known_pos += n;
        known_line += lines;
    }
    for (int m = 0; m < MARKS; m++)
        if (marks[m] != NOWHERE && (marks[m] > pos || (marks[m] == pos && (m == MARK_NEXT || m == MARK_AT))))
            marks[m] += n;
    text_none = false;
    text_changed = true;
}

static void insert_raw(size_t pos, const char *s, size_t n)
{
    move_gap(pos);
    memcpy(block + gap_at, s, n);
    gap_at += n;
    text_len += n;
    inserted(pos, n);
}

// Has room for n bytes in the gap and in the record of changes, and puts them in the latter.
static bool prepare(size_t pos, size_t n)
{
    if (!make_room(n + sizeof(struct record) + 64) || !keep_undo(pos, n, false))
        return false;
    if (gap() < n)
        squeeze();
    return true;
}

bool text_insert(size_t pos, const char *s, size_t n)
{
    if (!n)
        return true;
    if (!prepare(pos, n))
        return false;
    insert_raw(pos, s, n);
    return true;
}

bool text_insert_kept(size_t pos, int k, size_t from, size_t n)
{
    if (!n)
        return true;
    if (!prepare(pos, n))
        return false;
    insert_raw(pos, keep_data(k) + from, n);
    return true;
}

static void delete_raw(size_t from, size_t to)
{
    size_t n = to - from, lines = newlines_in(from, to);
    // the line that :g was to go on with is now part of the one before
    bool joined = marks[MARK_NEXT] != NOWHERE && marks[MARK_NEXT] > from && marks[MARK_NEXT] < to && text_at(to - 1) != '\n';

    if (known_pos > to) {
        known_pos -= n;
        known_line -= lines;
    } else if (known_pos > from) {
        known_pos = 0;
        known_line = 1;
    }
    // the gap is taken to whichever end is nearer
    if (gap_at < from || gap_at > to)
        move_gap(gap_at < from ? from : to);
    gap_at = from;
    text_len -= n;
    text_lines -= lines;
    for (int m = 0; m < MARKS; m++)
        if (marks[m] != NOWHERE && marks[m] > from)
            marks[m] = marks[m] >= to ? marks[m] - n : from;
    if (joined)
        marks[MARK_NEXT] = line_next(from);
    text_changed = true;
}

bool text_delete(size_t from, size_t to)
{
    if (from >= to)
        return true;

    if (!keep_undo(from, to - from, true)) {
        // a deletion that cannot be undone has to be asked for, and leaves nothing older to undo
        say("Can't be undone. Delete anyway? (y/n)");
        screen_refresh();
        if (read_key() != 'y') {
            say("Not deleted");
            errno = ENOMEM;
            return false;
        }
        say("%s", "");
        kept[KEEP_UNDO].len = kept[KEEP_REDO].len = 0;
        undo_lost = true;
        // what the command goes on to do could not be undone without this
        recording = false;
    }
    delete_raw(from, to);
    if (!text_len || text_at(text_len - 1) != '\n') {
        bool none = !text_len;

        if (!text_insert(text_len, "\n", 1))
            return false;
        text_none = none;
    }
    return true;
}

long text_read(size_t pos, int fd)
{
    size_t total = 0;
    long got;

    move_gap(pos);
    for (;;) {
        // enough is left for the record of it, and to go on working
        if (gap() < 1024 + 256 && !make_room(1024 + 256)) {
            got = -1;
            break;
        }
        got = read(fd, block + gap_at, gap() - 256 < 65536 ? gap() - 256 : 65536);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            break;
        gap_at += (size_t)got;
        text_len += (size_t)got;
        total += (size_t)got;
    }
    if (got < 0) {
        gap_at -= total;
        text_len -= total;
        return -1;
    }
    if (total) {
        inserted(pos, total);
        if (!keep_undo(pos, total, false)) {
            delete_raw(pos, pos + total);
            errno = ENOMEM;
            return -1;
        }
        began_with_none &= recording;
    }
    return (long)total;
}

// ---- lines

size_t line_start(size_t pos)
{
    while (pos > 0) {
        size_t n;
        const char *s = text_before(pos, &n), *p = s + n;

        while (p > s)
            if (*--p == '\n')
                return pos - n + (size_t)(p - s) + 1;
        pos -= n;
    }
    return 0;
}

size_t line_end(size_t pos)
{
    while (pos < text_len) {
        size_t n;
        const char *s = text_from(pos, &n), *p = memchr(s, '\n', n);

        if (p)
            return pos + (size_t)(p - s);
        pos += n;
    }
    return text_len;
}

size_t line_next(size_t pos)
{
    size_t end = line_end(pos);

    return end < text_len ? end + 1 : text_len;
}

size_t line_number(size_t pos)
{
    size_t start = line_start(pos);

    if (start >= known_pos)
        known_line += newlines_in(known_pos, start);
    else if (start < known_pos - start)
        known_line = 1 + newlines_in(0, start);
    else
        known_line -= newlines_in(start, known_pos);
    known_pos = start;
    return known_line;
}

size_t line_at(size_t number)
{
    if (number > text_lines)
        number = text_lines;
    if (number <= 1)
        return 0;
    if (number < known_line && number < known_line - number) {
        known_pos = 0;
        known_line = 1;
    } else if (number > known_line && text_lines - number < number - known_line) {
        known_pos = line_start(text_len - 1);
        known_line = text_lines;
    }
    while (known_line < number) {
        known_pos = line_next(known_pos);
        known_line++;
    }
    while (known_line > number) {
        known_pos = line_start(known_pos - 1);
        known_line--;
    }
    return known_pos;
}

// ---- characters

int char_at(size_t pos, size_t *len)
{
    int c = text_at(pos);
    size_t n;

    *len = 1;
    if (c < 0x80)
        return c;
    n = c >= 0xc2 && c < 0xe0 ? 2 : c >= 0xe0 && c < 0xf0 ? 3 : c >= 0xf0 && c < 0xf5 ? 4 : 0;
    if (!n)
        return -1;

    int code = c & (0xff >> (n + 1));

    for (size_t i = 1; i < n; i++) {
        c = text_at(pos + i);
        if ((c & 0xc0) != 0x80)
            return -1;
        code = code << 6 | (c & 0x3f);
    }
    // forms longer than they need be, and halves of pairs, are not characters
    if ((n == 3 && code < 0x800) || (n == 4 && (code < 0x10000 || code > 0x10ffff)) || (code >= 0xd800 && code < 0xe000))
        return -1;
    *len = n;
    return code;
}

size_t next_char(size_t pos)
{
    size_t len;

    char_at(pos, &len);
    return pos + len;
}

size_t prev_char(size_t pos)
{
    for (size_t back = 2; back <= 4 && back <= pos; back++) {
        size_t len;

        if (char_at(pos - back, &len) >= 0 && len == back)
            return pos - back;
    }
    return pos ? pos - 1 : 0;
}

// ---- undo

void undo_group(size_t at)
{
    group_begins = recording = true;
    group_cursor = at;
}

// Has undoing the command bring the cursor here, if it has changed nothing yet.
void undo_from(size_t at)
{
    if (group_begins)
        group_cursor = at;
}

// Takes back the last command's changes, or makes them again, keeping what the other way needs.
bool undo_step(bool redo, size_t *at)
{
    int from = redo ? KEEP_REDO : KEEP_UNDO, to = redo ? KEEP_UNDO : KEEP_REDO;
    size_t first = NOWHERE, was = 0;
    bool begins = true, keeping = true;

    if (!kept[from].len)
        return false;
    recording = false;
    for (;;) {
        struct record r = record_before(from, kept[from].len);
        size_t len = r.len & LENGTH;

        kept[from].len -= sizeof r;
        was = r.cursor;
        if (r.len & DELETED) {
            size_t left = len;

            // a part at a time, as the text may not fit in the gap as well as here
            while (left) {
                size_t part = left, room;

                if (gap() < left)
                    squeeze();
                room = gap();
                if (part > room)
                    part = room;
                if (!part && (redo || !kept[KEEP_REDO].len)) {
                    undo_lost = true;
                    return false;
                }
                if (!part) {
                    kept[KEEP_REDO].len = 0;
                    keeping = false;
                    continue;
                }
                insert_raw(r.pos, keep_data(from) + kept[from].len - part, part);
                kept[from].len -= part;
                left -= part;
            }
            if (keeping && gap() < 2 * sizeof r + 64)
                squeeze();
            if (keeping && gap() >= 2 * sizeof r + 64)
                keep_add(to, (char *)&(struct record){ r.pos, (uint32_t)len | (begins ? BEGINS : 0), r.cursor }, sizeof r);
            else
                keeping = false;
        } else {
            if (keeping && gap() < len + 2 * sizeof r + 64)
                squeeze();
            if (keeping && gap() >= len + 2 * sizeof r + 64)
                record(to, r.pos, len, true, begins, r.cursor);
            else
                keeping = false;
            delete_raw(r.pos, r.pos + len);
        }
        // with a part of it missing, none of it could be put back rightly
        if (!keeping)
            kept[to].len = 0;
        begins = false;
        if (r.pos < first)
            first = r.pos;
        if (r.len & BEGINS)
            break;
    }
    if (first >= text_len)
        first = text_len - 1;

    size_t line = line_start(first), before = line_start(was < text_len ? was : text_len - 1);

    // for a line that was opened or put in below the cursor's
    if (line > 0 && line_next(before) == line)
        line = before;
    *at = before == line && !redo ? was : indent_end(line);
    text_none = text_len == 1 && began_with_none;
    return true;
}
