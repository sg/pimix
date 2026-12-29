// Regular expressions, as vi has them: POSIX basic ones, with \< \> \+ \? and \| as well.
//
// The C library's take the text as one string of bytes. These read it where it is, in the two
// parts it is held in, and by characters, so that a dot does not match half of an é.
//
// A pattern becomes instructions for a matcher that tries one way, then goes back to try the
// next. What one character matches is repeated without going deeper for each repetition, which
// is what keeps .* on a long line within a small stack.

#include <ctype.h>
#include <string.h>

#include "vi.h"

enum {
    CHAR,    // code
    ANY,
    SET,     // from code, x parts; negated if arg
    BOL,
    EOL,
    BOW,
    EOW,
    SAVE,    // the place of an end of a group
    BACK,    // what a group matched
    SPLIT,   // x first, then code
    JUMP,    // x
    REPEAT,  // the instruction after it, x to code times
    ENTER,   // a turn of a loop begins
    TURN,    // and ends: stop if it matched nothing
    MATCH,
};

struct instruction {
    uint8_t op, arg;
    uint16_t x;
    uint32_t code;
};

#define PROGRAM 160
#define SET_PARTS 96
#define LOOPS 10
#define MANY 0xffff
#define MOST_STEPS 2000000

static struct instruction program[PROGRAM];
static int length;
static struct {
    uint32_t from, to;
} set_parts[SET_PARTS];
static int nparts;
static bool fold;
static const char *error;
static const char *at;
static int groups, loops;

bool regex_gave_up;
int regex_deepest = 2000;

static uint32_t folded(uint32_t c)
{
    if (c < 0x80)
        return (uint32_t)tolower((int)c);
    return c >= 0xc0 && c < 0xdf && c != 0xd7 ? c + 0x20 : c;
}

// ---- compiling

static uint32_t take_char(void)
{
    unsigned char c = (unsigned char)*at++;
    int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc2 ? 1 : 0;
    uint32_t code = more ? c & (0x3fu >> more) : c;

    for (int i = 0; i < more; i++)
        if (((unsigned char)at[i] & 0xc0) != 0x80)
            // a byte that is no character is matched as one: see code_at
            return 0x200000u | c;
    if (c >= 0x80 && !more)
        return 0x200000u | c;
    while (more--)
        code = code << 6 | ((unsigned char)*at++ & 0x3f);
    return code;
}

static void emit(int op, int arg, int x, uint32_t code)
{
    if (length == PROGRAM) {
        error = "Pattern too long";
        length = 0;
    }
    program[length++] = (struct instruction){ (uint8_t)op, (uint8_t)arg, (uint16_t)x, code };
}

// Makes room for n instructions before those from where on, whose jumps among each other move too.
static void open_up(int where, int n)
{
    if (length + n > PROGRAM) {
        error = "Pattern too long";
        return;
    }
    memmove(program + where + n, program + where, (size_t)(length - where) * sizeof *program);
    length += n;
    for (int i = where + n; i < length; i++) {
        if (program[i].op == SPLIT || program[i].op == JUMP)
            program[i].x = (uint16_t)(program[i].x + n);
        if (program[i].op == SPLIT)
            program[i].code += (uint32_t)n;
    }
}

static void add_part(uint32_t from, uint32_t to)
{
    if (nparts == SET_PARTS) {
        error = "Pattern too long";
        return;
    }
    set_parts[nparts].from = from;
    set_parts[nparts++].to = to;
}

static void add_class(int (*is)(int))
{
    int from = -1;

    for (int c = 0; c <= 0x80; c++) {
        bool in = c < 0x80 && is(c);

        if (in && from < 0)
            from = c;
        if (!in && from >= 0) {
            add_part((uint32_t)from, (uint32_t)c - 1);
            from = -1;
        }
    }
}

static void bracket(void)
{
    static const struct {
        const char *name;
        int (*is)(int);
    } classes[] = {
        { "[:alnum:]", isalnum }, { "[:alpha:]", isalpha }, { "[:blank:]", isblank }, { "[:cntrl:]", iscntrl },
        { "[:digit:]", isdigit }, { "[:graph:]", isgraph }, { "[:lower:]", islower }, { "[:print:]", isprint },
        { "[:punct:]", ispunct }, { "[:space:]", isspace }, { "[:upper:]", isupper }, { "[:xdigit:]", isxdigit },
    };
    int first = nparts, negated = 0;
    const char *start;

    if (*at == '^') {
        negated = 1;
        at++;
    }
    start = at;
    while (*at && (*at != ']' || at == start) && !error) {
        bool class = false;

        for (size_t i = 0; *at == '[' && i < sizeof classes / sizeof *classes && !class; i++) {
            size_t n = strlen(classes[i].name);

            if (strncmp(at, classes[i].name, n) == 0) {
                add_class(classes[i].is);
                at += n;
                class = true;
            }
        }
        if (class)
            continue;

        uint32_t from, to;

        if (at[0] == '\\' && (at[1] == 't' || at[1] == 'r')) {
            from = at[1] == 't' ? '\t' : '\r';
            at += 2;
        } else {
            if (at[0] == '\\' && at[1] && strchr("]\\^-/", at[1]))
                at++;
            from = take_char();
        }
        to = from;

        if (*at == '-' && at[1] && at[1] != ']') {
            at++;
            if (*at == '\\' && at[1])
                at++;
            to = take_char();
            if (to < from)
                error = "Bad range in []";
        }
        add_part(from, to);
    }
    if (*at != ']') {
        error = "[ without ]";
        return;
    }
    at++;
    emit(SET, negated, nparts - first, (uint32_t)first);
}

static int number(void)
{
    int n = 0;

    while (*at >= '0' && *at <= '9')
        if ((n = n * 10 + (*at++ - '0')) > 30000)
            n = 30000;
    return n;
}

// Repeats what the instructions from start on match.
static void repeated(int start, int least, int most, bool simple)
{
    if (simple) {
        open_up(start, 1);
        if (!error)
            program[start] = (struct instruction){ REPEAT, 0, (uint16_t)least, (uint32_t)most };
        return;
    }

    int n = length - start;
    struct instruction body[40];

    if (least == 0 && most == MANY) {
        int loop = loops++;

        if (loop >= LOOPS) {
            error = "Pattern too long";
            return;
        }
        open_up(start, 2);
        if (error)
            return;
        program[start] = (struct instruction){ SPLIT, 0, (uint16_t)(start + 1), (uint32_t)(length + 2) };
        program[start + 1] = (struct instruction){ ENTER, (uint8_t)loop, 0, 0 };
        emit(TURN, loop, 0, 0);
        emit(JUMP, 0, start, 0);
        return;
    }
    if (n > (int)(sizeof body / sizeof *body)) {
        error = "Pattern too long";
        return;
    }
    // the group is written out as many times as it has to match, then as often as it may
    memcpy(body, program + start, (size_t)n * sizeof *body);
    length = start;
    for (int i = 0; (i < least || (most != MANY && i < most) || (most == MANY && i == least)) && !error; i++) {
        int from = length;

        for (int j = 0; j < n; j++) {
            struct instruction in = body[j];

            if (in.op == SPLIT || in.op == JUMP)
                in.x = (uint16_t)(in.x + from - start);
            if (in.op == SPLIT)
                in.code += (uint32_t)(from - start);
            emit(in.op, in.arg, in.x, in.code);
        }
        if (i >= least && most == MANY) {
            repeated(from, 0, MANY, false);
        } else if (i >= least) {
            open_up(from, 1);
            if (!error)
                program[from] = (struct instruction){ SPLIT, 0, (uint16_t)(from + 1), (uint32_t)length };
        }
    }
}

static void alternatives(void);

static bool branch_ends(void)
{
    return !*at || (at[0] == '\\' && (at[1] == ')' || at[1] == '|'));
}

static void set_of(int negated, int (*is)(int), uint32_t more)
{
    int first = nparts;

    add_class(is);
    add_part(more, more);
    // letters with accents and those of other alphabets are parts of words
    if (is == isalnum)
        add_part(0x80, 0x10ffff);
    emit(SET, negated, nparts - first, (uint32_t)first);
}

// One thing to match; false if it is one that is not repeated.
static bool atom(bool *simple)
{
    char c = *at;

    *simple = true;
    if (c == '.') {
        at++;
        emit(ANY, 0, 0, 0);
    } else if (c == '[') {
        at++;
        bracket();
    } else if (c != '\\' || !at[1]) {
        emit(CHAR, 0, 0, fold ? folded(take_char()) : take_char());
    } else {
        at++;
        c = *at;
        if (c == '(') {
            int group = ++groups;

            at++;
            *simple = false;
            if (group >= GROUPS) {
                error = "Too many \\(";
                return false;
            }
            emit(SAVE, group * 2, 0, 0);
            alternatives();
            if (error)
                return false;
            if (at[0] != '\\' || at[1] != ')') {
                error = "\\( without \\)";
                return false;
            }
            at += 2;
            emit(SAVE, group * 2 + 1, 0, 0);
        } else if (c == '<' || c == '>') {
            at++;
            emit(c == '<' ? BOW : EOW, 0, 0, 0);
            return false;
        } else if (c >= '1' && c <= '9') {
            at++;
            *simple = false;
            if (c - '0' > groups)
                error = "No such \\(";
            emit(BACK, c - '0', 0, 0);
        } else if (strchr("sSdDwW", c)) {
            at++;
            if (c == 's' || c == 'S')
                set_of(c == 'S', isblank, ' ');
            else if (c == 'd' || c == 'D')
                set_of(c == 'D', isdigit, '0');
            else
                set_of(c == 'W', isalnum, '_');
        } else if (c == 't' || c == 'r') {
            at++;
            emit(CHAR, 0, 0, c == 't' ? '\t' : '\r');
        } else {
            emit(CHAR, 0, 0, fold ? folded(take_char()) : take_char());
        }
    }
    return true;
}

static void branch(void)
{
    if (*at == '^') {
        at++;
        emit(BOL, 0, 0, 0);
    }
    // with nothing before it to repeat, a star is a star
    if (*at == '*') {
        at++;
        emit(CHAR, 0, 0, '*');
        if (*at == '*') {
            at++;
            repeated(length - 1, 0, MANY, true);
        }
    }
    while (!branch_ends() && !error) {
        int start = length;
        bool simple, repeats;

        if (*at == '$') {
            at++;
            if (branch_ends())
                emit(EOL, 0, 0, 0);
            else
                at--;
        }
        if (length > start)
            break;
        repeats = atom(&simple);
        while (repeats && !error) {
            if (*at == '*') {
                at++;
                repeated(start, 0, MANY, simple);
            } else if (at[0] == '\\' && at[1] == '+') {
                at += 2;
                repeated(start, 1, MANY, simple);
            } else if (at[0] == '\\' && (at[1] == '?' || at[1] == '=')) {
                at += 2;
                repeated(start, 0, 1, simple);
            } else if (at[0] == '\\' && at[1] == '{') {
                int least, most;

                at += 2;
                least = most = number();
                if (*at == ',') {
                    at++;
                    most = *at >= '0' && *at <= '9' ? number() : MANY;
                }
                if (*at == '\\')
                    at++;
                if (*at != '}' || most < least)
                    error = "Bad \\{\\}";
                else
                    at++;
                repeated(start, least, most, simple);
            } else {
                break;
            }
            // what has been repeated can only be repeated again as a group
            simple = false;
        }
    }
}

static void alternatives(void)
{
    int start = length, jump;

    branch();
    if (error || at[0] != '\\' || at[1] != '|')
        return;
    at += 2;
    open_up(start, 1);
    if (error)
        return;
    jump = length;
    emit(JUMP, 0, 0, 0);
    program[start] = (struct instruction){ SPLIT, 0, (uint16_t)(start + 1), (uint32_t)length };
    alternatives();
    program[jump].x = (uint16_t)length;
}

const char *regex_compile(const char *pattern, bool any_case)
{
    at = pattern;
    fold = any_case;
    error = NULL;
    length = nparts = groups = loops = 0;
    alternatives();
    if (!error && *at)
        error = "\\) without \\(";
    emit(MATCH, 0, 0, 0);
    if (error) {
        length = 0;
        emit(MATCH, 0, 0, 0);
    }
    return error;
}

// ---- matching

static size_t line, line_stop;
static size_t saves[GROUPS * 2], entered[LOOPS];
static size_t match_end;

// What saves and entered held before, for going back to try another way.
#define TRAIL 200
static struct {
    size_t *what, was;
} trail[TRAIL];
static int trail_len;

static bool change(size_t *what, size_t to)
{
    if (trail_len == TRAIL) {
        regex_gave_up = true;
        return false;
    }
    trail[trail_len].what = what;
    trail[trail_len++].was = *what;
    *what = to;
    return true;
}

static void go_back(int to)
{
    while (trail_len > to) {
        trail_len--;
        *trail[trail_len].what = trail[trail_len].was;
    }
}
static int deep;
static unsigned long steps;

static uint32_t code_at(size_t pos, size_t *len)
{
    int c = char_at(pos, len);

    return c < 0 ? 0x200000u | (uint32_t)text_at(pos) : (uint32_t)c;
}

static bool word_at(size_t pos)
{
    int c = pos < line_stop ? text_at(pos) : ' ';

    return c >= 0x80 || c == '_' || isalnum(c);
}

// Whether an instruction that matches one character matches the one at pos, and its length.
static bool one(const struct instruction *in, size_t pos, size_t *len)
{
    uint32_t c;

    if (pos >= line_stop)
        return false;
    c = code_at(pos, len);
    if (in->op == ANY)
        return true;
    if (in->op == CHAR)
        return c == in->code || (fold && folded(c) == in->code);
    for (unsigned i = 0; i < in->x; i++) {
        uint32_t from = set_parts[in->code + i].from, to = set_parts[in->code + i].to;

        if ((c >= from && c <= to) ||
            (fold && c < 0x80 && (((uint32_t)tolower((int)c) >= from && (uint32_t)tolower((int)c) <= to) ||
                                  ((uint32_t)toupper((int)c) >= from && (uint32_t)toupper((int)c) <= to))))
            return !in->arg;
    }
    return in->arg;
}

static bool run(int pc, size_t pos)
{
    size_t len;
    int had;
    bool ok;

    if (deep >= regex_deepest || regex_gave_up) {
        regex_gave_up = true;
        return false;
    }
    for (;; pc++) {
        const struct instruction *in = &program[pc];

        if (++steps > MOST_STEPS) {
            regex_gave_up = true;
            return false;
        }
        switch (in->op) {
        case CHAR:
        case ANY:
        case SET:
            if (!one(in, pos, &len))
                return false;
            pos += len;
            break;
        case BOL:
            if (pos != line)
                return false;
            break;
        case EOL:
            if (pos != line_stop)
                return false;
            break;
        case BOW:
            if (!word_at(pos) || (pos > line && word_at(pos - 1)))
                return false;
            break;
        case EOW:
            if (word_at(pos) || pos == line || !word_at(pos - 1))
                return false;
            break;
        case SAVE:
            if (!change(&saves[in->arg], pos))
                return false;
            break;
        case BACK: {
            size_t from = saves[in->arg * 2], to = saves[in->arg * 2 + 1];

            // a group that has not matched is taken as empty
            for (; from != NOWHERE && to != NOWHERE && from < to; from++, pos++) {
                if (pos >= line_stop)
                    return false;

                uint32_t a = (uint32_t)text_at(from), b = (uint32_t)text_at(pos);

                if (a != b && !(fold && folded(a) == folded(b)))
                    return false;
            }
            break;
        }
        case SPLIT:
            had = trail_len;
            deep++;
            ok = run(in->x, pos);
            deep--;
            if (ok)
                return true;
            go_back(had);
            pc = (int)in->code - 1;
            break;
        case JUMP: pc = in->x - 1; break;
        case ENTER:
            if (!change(&entered[in->arg], pos))
                return false;
            break;
        case TURN:
            if (pos == entered[in->arg])
                return false;
            break;
        case REPEAT: {
            const struct instruction *what = in + 1, *then = in + 2;
            uint32_t count = 0;

            had = trail_len;
            while ((count < in->code || in->code == MANY) && one(what, pos, &len)) {
                pos += len;
                count++;
                steps++;
            }
            for (; count >= in->x; count--, pos = prev_char(pos)) {
                if (then->op != CHAR || one(then, pos, &len)) {
                    deep++;
                    ok = run(pc + 2, pos);
                    deep--;
                    if (ok)
                        return true;
                    go_back(had);
                }
                if (!count || regex_gave_up)
                    break;
            }
            return false;
        }
        case MATCH: match_end = pos; return true;
        }
    }
}

bool regex_find(size_t start, size_t end, size_t from, struct match *m)
{
    int first = 0;

    line = start;
    line_stop = end;
    steps = 0;
    deep = 0;
    regex_gave_up = false;
    while (program[first].op == SAVE)
        first++;
    for (size_t pos = from; pos <= end; pos = next_char(pos)) {
        if (program[first].op == BOL && pos > start)
            return false;
        if (program[first].op == CHAR && !fold && program[first].code < 0x80) {
            // most lines have no match, and this passes over them quickly
            for (;;) {
                size_t n;
                const char *s, *p;

                if (pos >= end)
                    return false;
                s = text_from(pos, &n);
                if (n > end - pos)
                    n = end - pos;
                p = memchr(s, (int)program[first].code, n);
                if (p) {
                    pos += (size_t)(p - s);
                    break;
                }
                pos += n;
            }
        }
        for (int i = 0; i < GROUPS * 2; i++)
            saves[i] = NOWHERE;
        trail_len = 0;
        if (run(0, pos)) {
            for (int i = 0; i < GROUPS; i++) {
                m->from[i] = saves[i * 2];
                m->to[i] = saves[i * 2 + 1];
            }
            m->from[0] = pos;
            m->to[0] = match_end;
            return true;
        }
        if (regex_gave_up)
            return false;
    }
    return false;
}
