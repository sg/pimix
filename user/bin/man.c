// man: shows the manual pages.
//
//   man [SECTION] NAME...     formats the page for each name, through a pager on a terminal
//   man -k WORD...            lists the pages whose names or one-line descriptions have a word in them
//   man -w [SECTION] NAME...  says which file each page is in
//   man -l FILE...            formats the files given rather than looking pages up
//   man -W ...                also says, on stderr, what in a page could not be formatted
//
// A page is looked for as DIRECTORY/manSECTION/NAME.SECTION in each directory of MANPATH
// (/usr/share/man unless set), and then by the names in each page's NAME section, so that one
// page can serve several programs. Pages may be written in mdoc, the language of BSD's and
// sbase's manual pages, or in man(7), the older one that most other pages are written in, with
// the parts of roff those use: strings, number registers, macros, conditions and included files.
// This formats what such pages use, not the whole of roff. On a terminal a page is formatted to
// the terminal's width, with bold and underlined words, and goes through the pager MANPAGER or
// PAGER, "more" if neither is set. It is formatted whole first, into a file in TMPDIR, or /tmp.

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define BODY 5     // where the text under a heading begins
#define SUBHEAD 3  // where the heading of a subsection begins
#define INDENT 6   // what -offset indent and .Dl indent by
// The longest line that is made or read, which is less when there is less memory.
#ifndef TEXT_MOST
#define TEXT_MOST 4096
#endif
#define TEXT_LEAST 1024
// what is to be left for everything else on the heap
#define TEXT_SPARE (20 * 1024)
#define MAX_ARGS 64
#define MAX_NEST 8
#define MAX_COLUMNS 8
#define MAX_DEFINED 64
#define MAX_DEPTH 8   // of macros, conditions and included files within each other

// In a word: a space that the line is not broken at, and a change of font (followed by B, I or R).
#define NBSP '\001'
#define FONT '\002'
// where \& was: nothing to show, but what comes before it does not end a sentence
#define ZERO '\003'

static const char *const sections[] = { "1", "8", "6", "4", "5", "7", "2", "3", "9" };

static int width = 78;
static int fancy;
static int warn_unknown;
static const char *page_file;
static int page_line;
static int failed_output;

// ---- the line being made

// The buffers for lines are one piece of memory from the start, a part of it for each: the
// functions that format macros call each other in turn, and a program's stack here is small.
enum {
    T_OUT, T_REFERENCE, T_MOVE_UNIT_SAVED, T_RAW_BUFFER, T_TEXT_BUFFER, T_TEXT_BUFFER_REST,
    T_FONT_WORDS_FLAG, T_TEXT_WORDS_W, T_USUAL_SENTENCE_SENTENCE_TEXT, T_REFERENCE_PART_TEXT,
    T_CALL_REF, T_CALL_TEXT, T_CALL_CALL_TEXT, T_CALL_INCLUDE, T_CALL_TEXT2, T_TEXT_LINE_D,
    T_TEXT_LINE_LINE, T_TEXT_LINE_W, T_MARKED_WORDS_W, T_MAN_MACRO_LINE_TEXT, T_TABLE_CELLS_D,
    T_TABLE_CELLS_RAW, T_TABLE_RULE_RULE, T_TABLE_FLUSH_LINE, T_TABLE_FLUSH_PART,
    T_TABLE_LINE_D, T_SUMMARY_LINE, T_SUMMARY_TEXT, T_SUMMARY_PART,
    TEXTS
};
static size_t text_max;
static char *texts;
#define TEXT(n) (texts + (n) * text_max)

static char *out;
static size_t out_len;
static int col;            // columns the line takes so far
static int words;          // words on it
static int line_font = 'R';
static size_t unit_byte;   // where the last run of words with no space between them began
static int unit_col, unit_alone;
static int margin;         // where a line begins
static int attach;         // 0: a space before the next word; 1: none; 2: none, but it may begin a new line
static int spacing = 1;    // .Sm
// With spacing off, as groff does, a word goes right after the last one if that came from a
// macro while spacing was off.
static int from_text, after_unspaced;
static int want_blank;
static int written;        // lines written so far
static int after_heading;  // nothing has been written under the last heading yet
static int nofill;
static int keep;           // what is being added is not to be broken across lines
static int sentence;       // the last word ended a sentence, which gets two spaces after it
static char last_word[8];

// ---- what the page has said about itself

static char title[64], section[16], date[64], os[64], page_name[64], heading[64];
static char volume_text[64];
static int header_done, synopsis_names;
static int man_pages, mdoc_pages;  // which language the page turned out to be in

// ---- man(7)'s paragraphs

static int man_base;              // where paragraphs begin, moved by .RS
static int man_indent;            // the indent of .TP, .IP and .HP, kept until .PP or a heading
static int man_saved[MAX_NEST][2];  // man_base and man_indent from before each .RS
static int man_insets;
static int man_tag;               // the next line with words on it is the tag of a .TP
static int next_font;             // .B and the like with no words: the font of the next line
static int next_heading;          // .SH ('H') or .SS ('S') with no words: the next line is the heading
static int compact;               // .PD 0: no blank line between paragraphs
static char link_target[256];     // .UR and .MT

struct list {
    char type;  // t(ag), b(ullet), d(ash), e(num), i(tem), c(olumn), o(hang), n (inset)
    int offset, width, compact, count, saved_margin;
    int columns, column_width[MAX_COLUMNS];
};
static struct list lists[MAX_NEST];
static int nlists;

struct block {
    int saved_margin, saved_nofill;
};
static struct block blocks[MAX_NEST];
static int nblocks;

// .Xo on an item's line: the item's tag goes on until .Xc
static int tag_open;
// .Fo: the arguments of a function, until .Fc
static int function_args = -1;
// .Rs: parts of a reference, until .Re
static int in_reference;
static char *reference;
static int reference_authors;
static int continue_line;  // \c

// Adds to the end of the text in a buffer, as much as there is room for.
static void append(char *buffer, size_t size, const char *format, ...)
{
    size_t len = strlen(buffer);
    va_list ap;

    if (len >= size - 1)
        return;
    va_start(ap, format);
    vsnprintf(buffer + len, size - len, format, ap);
    va_end(ap);
}

static void warn_page(const char *what, const char *name)
{
    if (warn_unknown)
        fprintf(stderr, "man: %s:%d: %s%s\n", page_file, page_line, what, name);
}

// ---- writing

static void put(const char *s, size_t n)
{
    if (out_len + n >= text_max - 8)
        n = out_len < text_max - 8 ? text_max - 8 - out_len : 0;
    memcpy(out + out_len, s, n);
    out_len += n;
}

static void put_str(const char *s)
{
    put(s, strlen(s));
}

static void use_font(int f)
{
    if (!fancy || f == line_font)
        return;
    if (line_font != 'R')
        put_str("\033[0m");
    if (f == 'B')
        put_str("\033[1m");
    else if (f == 'I')
        put_str("\033[4m");
    line_font = f;
}

static void emit(const char *s)
{
    if (fputs(s, stdout) == EOF)
        failed_output = 1;
}

static void header(void);

static void break_line(void)
{
    if (!words && !col)
        return;
    use_font('R');
    while (out_len && out[out_len - 1] == ' ')
        out_len--;
    out[out_len++] = '\n';
    out[out_len] = 0;
    emit(out);
    out_len = 0;
    col = words = 0;
    attach = sentence = 0;
    written++;
}

// A blank line before what comes next, unless it comes right after a heading.
static void vspace(void)
{
    break_line();
    if (!after_heading)
        want_blank = 1;
}

static void start_line(int at)
{
    if (!header_done)
        header();
    if (want_blank && written)
        emit("\n");
    want_blank = 0;
    while (col < at && out_len < text_max - 8) {
        out[out_len++] = ' ';
        col++;
    }
}

// The columns a word takes on the terminal.
static int columns(const char *s)
{
    int n = 0;

    for (; *s; s++) {
        if (*s == FONT) {
            if (s[1])
                s++;
        } else if (*s != ZERO && (*s & 0xc0) != 0x80) {
            n++;
        }
    }
    return n;
}

// Moves the last run of words with no spaces between them to a line of its own.
static void move_unit(void)
{
    char *saved = TEXT(T_MOVE_UNIT_SAVED);
    size_t n = out_len - unit_byte;
    int cols = col - unit_col, font = line_font;

    memcpy(saved, out + unit_byte, n);
    out_len = unit_byte;
    col = unit_col;
    line_font = 'R';
    break_line();
    start_line(margin);
    unit_byte = out_len;
    unit_col = col;
    unit_alone = 1;
    put(saved, n);
    col += cols;
    line_font = font;
    words = 1;
}

// Adds a word to the line in a font, after a space unless attach says otherwise; a line with
// no room for it is ended first.
static void word(const char *w, int font)
{
    int n = columns(w), glue = attach == 1 || (!spacing && words && after_unspaced);
    int fresh = attach == 2;

    attach = 0;
    after_heading = 0;
    if (!words) {
        start_line(col ? col : margin);
        unit_byte = out_len;
        unit_col = col;
        unit_alone = 1;
    } else if (glue) {
        if (!nofill && col + n > width && !unit_alone)
            move_unit();
    } else if (keep && !fresh) {
        if (!nofill && col + 1 + n > width && !unit_alone)
            move_unit();
        if (!nofill && col + 1 + n > width) {
            // longer than a line, so broken after all
            break_line();
            start_line(margin);
            unit_byte = out_len;
            unit_col = col;
            unit_alone = 1;
        } else {
            use_font('R');
            put(" ", 1);
            col++;
        }
    } else {
        int space = fresh ? 0 : sentence && !nofill ? 2 : 1;

        if (!nofill && col + space + n > width) {
            break_line();
            start_line(margin);
        } else {
            use_font('R');
            for (int i = 0; i < space; i++)
                put(" ", 1);
            col += space;
        }
        unit_byte = out_len;
        unit_col = col;
        unit_alone = !words;
    }
    sentence = 0;
    int f = font;
    for (const char *s = w; *s; s++) {
        if (*s == FONT && s[1]) {
            f = *++s;
            continue;
        }
        if (*s != ZERO) {
            use_font(f);
            put(*s == NBSP ? " " : s, 1);
        }

        size_t len = strlen(last_word);
        if (len == sizeof last_word - 1)
            memmove(last_word, last_word + 1, len--);
        last_word[len] = *s;
        last_word[len + 1] = 0;
    }
    col += n;
    words++;
    after_unspaced = !spacing && !from_text;
}

// Two spaces follow a sentence that ends a line of the page, as they do in roff.
static void end_of_input_line(void)
{
    size_t n = strlen(last_word);

    while (n && strchr("\")]'", last_word[n - 1]))
        n--;
    // not after the dots that say more may follow
    if (!nofill && words && n && strchr(".!?", last_word[n - 1]) && !(n > 1 && last_word[n - 2] == '.'))
        sentence = 1;
    if (nofill)
        break_line();
}

static void pad_to(int at)
{
    use_font('R');
    while (col < at && out_len < text_max - 8) {
        out[out_len++] = ' ';
        col++;
    }
}

static void centred(const char *left, const char *middle, const char *right)
{
    int l = columns(left), m = columns(middle), r = columns(right);
    int room = width - l - m - r;

    if (room < 2) {
        middle = "";
        room = width - l - r;
        m = 0;
    }
    int before = room / 2, after = room - before;

    if (!*middle)
        before = room, after = 0;
    printf("%s%*s%s%*s%s\n", left, before > 1 ? before : 1, "", middle, after, "", right);
}

static const char *volume(void)
{
    static const char *const names[] = { "", "General Commands Manual", "System Calls Manual",
                                         "Library Functions Manual", "Device Drivers Manual",
                                         "File Formats Manual", "Games Manual",
                                         "Miscellaneous Information Manual", "System Manager's Manual",
                                         "Kernel Developer's Manual" };
    int n = section[0] - '0';

    return n >= 1 && n <= 9 ? names[n] : "";
}

static void header(void)
{
    char id[96];

    header_done = 1;
    snprintf(id, sizeof id, "%s(%s)", *title ? title : "UNTITLED", section);
    centred(id, *volume_text ? volume_text : volume(), id);
    written++;
    want_blank = 1;
}

static void footer(void)
{
    char id[96];

    break_line();
    if (!header_done)
        return;
    snprintf(id, sizeof id, "%s(%s)", *title ? title : "UNTITLED", section);
    emit("\n");
    // mdoc's .Os with nothing after it stands for this system, but man(7)'s .TH may leave it out
    centred(*os || man_pages ? os : "Pimix", date, id);
}

// ---- roff's escapes

struct special {
    const char *name, *text;
};

static const struct special specials[] = {
    { "em", "--" }, { "en", "-" },   { "hy", "-" },  { "mi", "-" },   { "aq", "'" },   { "dq", "\"" },
    { "lq", "\"" }, { "rq", "\"" },  { "oq", "`" },  { "cq", "'" },   { "bu", "o" },   { "ci", "O" },
    { "ba", "|" },  { "br", "|" },   { "bv", "|" },  { "ul", "_" },   { "ru", "_" },   { "rn", "-" },
    { "sl", "/" },  { "rs", "\\" },  { "ha", "^" },  { "ti", "~" },   { "ga", "`" },   { "aa", "'" },
    { "pl", "+" },  { "eq", "=" },   { "mu", "x" },  { "di", "/" },   { "+-", "+-" },  { "<=", "<=" },
    { ">=", ">=" }, { "!=", "!=" },  { "->", "->" }, { "<-", "<-" },  { "<>", "<>" },  { "if", "oo" },
    { "co", "(C)" }, { "rg", "(R)" }, { "tm", "tm" }, { "de", "o" },  { "la", "<" },   { "ra", ">" },
    { "Fo", "<<" }, { "Fc", ">>" },  { "fo", "<" },  { "fc", ">" },   { "lh", "<=" },  { "rh", "=>" },
    { "sc", "S" },  { "ps", "P" },   { "dg", "+" },  { "dd", "++" },  { "Lq", "\"" },  { "Rq", "\"" },
    { "q", "\"" },  { "R", "(R)" },  { "Tm", "(Tm)" }, { "Ba", "|" }, { "Le", "<=" },  { "Ge", ">=" },
    { "Lt", "<" },  { "Gt", ">" },   { "Pm", "+-" }, { "Ne", "!=" },  { "Am", "&" },   { "Px", "POSIX" },
    { "Ai", "ANSI" }, { "ss", "ss" }, { "ct", "c" },
};

// A character given by name, as in \(em or \[u2014]; with predefined set, one of the strings
// that \* gives without the page defining them, which are empty if unknown.
static const char *special(const char *name, int predefined)
{
    static char text[8];

    for (size_t i = 0; i < sizeof specials / sizeof specials[0]; i++)
        if (strcmp(specials[i].name, name) == 0)
            return specials[i].text;
    if (predefined)
        return "";
    // an accented letter, as \(:a, is shown as the letter
    if (strlen(name) == 2 && strchr(":'`^~,ova", name[0]) && isalpha((unsigned char)name[1])) {
        text[0] = name[1];
        text[1] = 0;
        return text;
    }
    size_t len = strlen(name);

    if (name[0] == 'u' && len >= 5 && len <= 7 && strspn(name + 1, "0123456789ABCDEFabcdef") == len - 1) {
        unsigned long c = strtoul(name + 1, NULL, 16);

        // punctuation is shown in ASCII, which every font here has
        if ((c >= 0x2010 && c <= 0x2013) || c == 0x2212)
            return "-";
        if (c == 0x2014 || c == 0x2015)
            return "--";
        if (c >= 0x2018 && c <= 0x201b)
            return "'";
        if (c >= 0x201c && c <= 0x201f)
            return "\"";
        if (c == 0x2022)
            return "o";
        if (c == 0x2026)
            return "...";
        if (c == 0xa0)
            return "\001";
        if (c < 0x80) {
            text[0] = (char)c;
            text[1] = 0;
        } else if (c < 0x800) {
            snprintf(text, sizeof text, "%c%c", 0xc0 | (int)(c >> 6), 0x80 | (int)(c & 0x3f));
        } else if (c < 0x10000) {
            snprintf(text, sizeof text, "%c%c%c", 0xe0 | (int)(c >> 12), 0x80 | (int)((c >> 6) & 0x3f),
                     0x80 | (int)(c & 0x3f));
        } else {
            snprintf(text, sizeof text, "%c%c%c%c", 0xf0 | (int)(c >> 18), 0x80 | (int)((c >> 12) & 0x3f),
                     0x80 | (int)((c >> 6) & 0x3f), 0x80 | (int)(c & 0x3f));
        }
        return text;
    }
    return "?";
}

// ---- what the page defines: strings, macros and number registers

struct defined {
    char name[24];
    char *text;
};
static struct defined strings[MAX_DEFINED], user_macros[MAX_DEFINED];
static int nstrings, nuser_macros;

struct number {
    char name[24];
    long value;
};
static struct number registers[MAX_DEFINED];
static int nregisters;
static int macro_argc;  // \n(.$, the arguments of the macro being run

static struct defined *find_defined(struct defined *table, int count, const char *name)
{
    for (int i = 0; i < count; i++)
        if (strcmp(table[i].name, name) == 0)
            return &table[i];
    return NULL;
}

static struct defined *define(struct defined *table, int *count, const char *name, const char *text, int add)
{
    struct defined *d = find_defined(table, *count, name);

    if (!d) {
        if (*count == MAX_DEFINED)
            return NULL;
        d = &table[(*count)++];
        snprintf(d->name, sizeof d->name, "%s", name);
        d->text = NULL;
    }
    size_t old = add && d->text ? strlen(d->text) : 0;
    char *t = malloc(old + strlen(text) + 1);

    if (!t)
        return d;
    memcpy(t, d->text ? d->text : "", old);
    strcpy(t + old, text);
    free(d->text);
    d->text = t;
    return d;
}

static void undefine(struct defined *table, int *count, const char *name)
{
    struct defined *d = find_defined(table, *count, name);

    if (d) {
        free(d->text);
        *d = table[--*count];
    }
}

static void forget_definitions(void)
{
    for (int i = 0; i < nstrings; i++)
        free(strings[i].text);
    for (int i = 0; i < nuser_macros; i++)
        free(user_macros[i].text);
    nstrings = nuser_macros = nregisters = 0;
}

static struct number *find_register(const char *name)
{
    for (int i = 0; i < nregisters; i++)
        if (strcmp(registers[i].name, name) == 0)
            return &registers[i];
    return NULL;
}

static void set_register(const char *name, long value)
{
    struct number *r = find_register(name);

    if (!r && nregisters < MAX_DEFINED) {
        r = &registers[nregisters++];
        snprintf(r->name, sizeof r->name, "%s", name);
    }
    if (r)
        r->value = value;
}

// Distances are kept in roff's units for a terminal: 24 to a character and 40 to a line.
static long register_value(const char *name)
{
    struct number *r = find_register(name);

    if (r)
        return r->value;
    // as groff does, so that pages use what it has rather than what other programs do
    if (strcmp(name, ".g") == 0)
        return 1;
    if (strcmp(name, ".H") == 0)
        return 24;
    if (strcmp(name, ".V") == 0 || strcmp(name, ".v") == 0)
        return 40;
    if (strcmp(name, ".$") == 0)
        return macro_argc;
    if (strcmp(name, ".l") == 0)
        return width * 24L;
    if (strcmp(name, ".i") == 0)
        return margin * 24L;
    if (strcmp(name, ".u") == 0)
        return !nofill;
    return 0;
}

static int font_of(const char *name)
{
    if (strcmp(name, "B") == 0 || strcmp(name, "3") == 0 || strcmp(name, "CB") == 0 || strcmp(name, "BI") == 0 ||
        strcmp(name, "4") == 0)
        return 'B';
    if (strcmp(name, "I") == 0 || strcmp(name, "2") == 0 || strcmp(name, "CI") == 0)
        return 'I';
    return 'R';
}

// The name after an escape that takes one: one character, two after '(', or any number in [].
static const char *escape_name(const char *s, char *name, size_t size)
{
    size_t n = 0;

    if (*s == '(') {
        for (s++; n < 2 && *s; s++)
            name[n++] = *s;
    } else if (*s == '[') {
        for (s++; *s && *s != ']'; s++)
            if (n < size - 1)
                name[n++] = *s;
        if (*s)
            s++;
    } else if (*s) {
        name[n++] = *s++;
    }
    name[n] = 0;
    return s;
}

static int text_font = 'R', previous_font = 'R';

// Turns roff's escapes into what they stand for, after the n bytes already in d. Fonts become
// FONT markers. A string the page defined is turned in turn, to a limited depth.
static size_t decode_into(const char *s, char *d, size_t n, size_t size, int level)
{
    char name[32];

#define ADD(c)                     \
    do {                           \
        char added_ = (char)(c);   \
                                   \
        if (n < size - 1)          \
            d[n++] = added_;       \
    } while (0)
    while (*s) {
        if (*s != '\\') {
            ADD(*s++);
            continue;
        }
        s++;
        int c = *s ? *s++ : 0;
        switch (c) {
        case 0:
            break;
        case 'e':
        case 'E':
        case '\\':
            ADD('\\');
            break;
        case '-':
            ADD('-');
            break;
        case ' ':
        case '~':
        case '0':
            ADD(NBSP);
            break;
        case 't':
            ADD(' ');
            break;
        case 'c':
            continue_line = 1;
            break;
        case '"':
        case '#':
            return n;
        case '(':
        case '[':
            s = escape_name(s - 1, name, sizeof name);
            for (const char *t = special(name, 0); *t; t++)
                ADD(*t);
            break;
        case 'C':
            // \C'name', a character by name
            if (*s) {
                char q = *s++;
                size_t k = 0;

                while (*s && *s != q && k < sizeof name - 1)
                    name[k++] = *s++;
                name[k] = 0;
                if (*s)
                    s++;
                for (const char *t = special(name, 0); *t; t++)
                    ADD(*t);
            }
            break;
        case '*': {
            s = escape_name(s, name, sizeof name);
            // arguments, as in \*[name arg], are left out
            name[strcspn(name, " ")] = 0;
            struct defined *def = find_defined(strings, nstrings, name);

            if (def && level < 4)
                n = decode_into(def->text, d, n, size, level + 1);
            else if (!def)
                for (const char *t = special(name, 1); *t; t++)
                    ADD(*t);
            break;
        }
        case 'f': {
            s = escape_name(s, name, sizeof name);
            int f = strcmp(name, "P") == 0 ? previous_font : font_of(name);

            previous_font = text_font;
            text_font = f;
            ADD(FONT);
            ADD(f);
            break;
        }
        case 'n': {
            char number[24];

            if (*s == '+' || *s == '-')
                s++;
            s = escape_name(s, name, sizeof name);
            snprintf(number, sizeof number, "%ld", register_value(name));
            for (const char *t = number; *t; t++)
                ADD(*t);
            break;
        }
        case 'g': case 'm': case 'M': case 'F': case 'Y': case 'V': case '$':
            // a register's format, colours, a family, a device's control, an environment
            // variable, a macro's argument outside a macro
            s = escape_name(s, name, sizeof name);
            break;
        case 's':
            if (*s == '+' || *s == '-')
                s++;
            if (*s == '(')
                s += strlen(s) < 3 ? strlen(s) : 3;
            else if (*s == '[')
                s = escape_name(s, name, sizeof name);
            else
                while (isdigit((unsigned char)*s))
                    s++;
            break;
        case 'h': case 'v': case 'w': case 'o': case 'b': case 'l': case 'L': case 'D': case 'N':
        case 'X': case 'Z': case 'x': case 'A': case 'H': case 'R': case 'S': case 'B':
            // escapes with an argument in quotes, which have nothing to show on a terminal
            if (*s) {
                char q = *s++;

                while (*s && *s != q)
                    s++;
                if (*s)
                    s++;
            }
            break;
        case '&':
        case ')':
            ADD(ZERO);
            break;
        case '|': case '^': case '%': case ':': case ',': case '/': case 'u': case 'z': case 'p':
        case 'd': case 'r': case 'a': case '{': case '}': case 'k':
            if (c == 'k' && *s)
                s = escape_name(s, name, sizeof name);
            break;
        default:
            ADD(c);
            break;
        }
    }
#undef ADD
    return n;
}

// Turns roff's escapes into what they stand for. The font in force at the start of the text is
// marked too, since \f lasts from one word to the next.
static void decode(const char *s, char *d, size_t size)
{
    size_t n = 0;

    if (text_font != 'R' && size > 3) {
        d[n++] = FONT;
        d[n++] = (char)text_font;
    }
    n = decode_into(s, d, n, size, 0);
    d[n] = 0;
}

// Takes the markers for fonts and the like out of decoded text, and the blanks at its ends.
static void strip_marks(char *s)
{
    char *to = s;

    for (const char *c = s; *c; c++) {
        if (*c == FONT) {
            if (c[1])
                c++;
        } else if (*c != ZERO) {
            *to++ = *c == NBSP ? ' ' : *c;
        }
    }
    *to = 0;
    while (to > s && to[-1] == ' ')
        *--to = 0;
    size_t lead = strspn(s, " ");

    memmove(s, s + lead, strlen(s + lead) + 1);
}

static void plain(const char *raw, char *d, size_t size)
{
    decode(raw, d, size);
    strip_marks(d);
}

// ---- the arguments of a macro

struct arg {
    const char *raw;   // as written, to tell a macro or a delimiter from text
    const char *text;  // with its escapes turned into what they stand for
    int quoted;
};

static char *raw_buffer;
static char *text_buffer;

// Splits what follows a macro into its arguments. In a column list a tab separates cells.
static int split_args(const char *s, struct arg *a, int columns_list)
{
    size_t r = 0, t = 0;
    int n = 0;

    while (*s && n < MAX_ARGS) {
        if (*s == '\t' && columns_list) {
            a[n].raw = "Ta";
            a[n].text = "";
            a[n++].quoted = 0;
            s++;
            continue;
        }
        if (*s == ' ' || *s == '\t') {
            s++;
            continue;
        }
        if (s[0] == '\\' && s[1] == '"')
            break;
        char *start = raw_buffer + r;
        int quoted = *s == '"';

        if (quoted) {
            for (s++; *s; s++) {
                if (*s == '"') {
                    if (s[1] != '"')
                        break;
                    s++;
                }
                if (r < text_max - 1)
                    raw_buffer[r++] = *s;
            }
            if (*s)
                s++;
        } else {
            while (*s && *s != ' ' && !(*s == '\t')) {
                if (*s == '\\' && s[1]) {
                    if (r < text_max - 2) {
                        raw_buffer[r++] = *s++;
                        raw_buffer[r++] = *s++;
                    } else {
                        s += 2;
                    }
                    continue;
                }
                if (r < text_max - 1)
                    raw_buffer[r++] = *s;
                s++;
            }
        }
        raw_buffer[r++] = 0;
        decode(start, text_buffer + t, 2 * text_max - t);
        a[n].raw = start;
        a[n].text = text_buffer + t;
        a[n].quoted = quoted;
        t += strlen(text_buffer + t) + 1;
        n++;
        if (r >= text_max - 2 || t >= 2 * text_max - 2)
            break;
    }
    return n;
}

enum { NOT_DELIMITER, OPEN, CLOSE, MIDDLE };

static int delimiter(const struct arg *a)
{
    if (a->quoted || !a->raw[0] || a->raw[1])
        return NOT_DELIMITER;
    if (strchr("([", a->raw[0]))
        return OPEN;
    if (strchr(".,;:?!)]", a->raw[0]))
        return CLOSE;
    if (a->raw[0] == '|')
        return MIDDLE;
    return NOT_DELIMITER;
}

// ---- macros

enum kind {
    M_FONT,      // words in a font, up to the next macro
    M_ENCLOSE,   // the rest of the line between two marks
    M_OPEN,      // the first of two marks, the second given by a macro of its own
    M_CLOSE,
    M_OTHER,     // handled one by one
};

struct macro {
    const char *name;
    char kind, font;
    const char *open, *close;  // the marks, or for M_FONT the words given when there are none
    char callable;
};

static const struct macro macros[] = {
    { "Ad", M_FONT, 'I', NULL, NULL, 1 },       { "An", M_FONT, 'R', NULL, NULL, 1 },
    { "Ar", M_FONT, 'I', "file ...", NULL, 1 }, { "Cd", M_FONT, 'B', NULL, NULL, 1 },
    { "Cm", M_FONT, 'B', NULL, NULL, 1 },       { "Dv", M_FONT, 'R', NULL, NULL, 1 },
    { "Em", M_FONT, 'I', NULL, NULL, 1 },       { "Er", M_FONT, 'R', NULL, NULL, 1 },
    { "Ev", M_FONT, 'R', NULL, NULL, 1 },       { "Fa", M_FONT, 'I', NULL, NULL, 1 },
    { "Fd", M_FONT, 'B', NULL, NULL, 1 },       { "Fl", M_FONT, 'B', "-", NULL, 1 },
    { "Ft", M_FONT, 'I', NULL, NULL, 1 },       { "Ic", M_FONT, 'B', NULL, NULL, 1 },
    { "Li", M_FONT, 'R', NULL, NULL, 1 },       { "Ms", M_FONT, 'B', NULL, NULL, 1 },
    { "Mt", M_FONT, 'I', "~", NULL, 1 },        { "No", M_FONT, 'R', NULL, NULL, 1 },
    { "Pa", M_FONT, 'I', "~", NULL, 1 },        { "Sx", M_FONT, 'R', NULL, NULL, 1 },
    { "Sy", M_FONT, 'B', NULL, NULL, 1 },       { "Tn", M_FONT, 'R', NULL, NULL, 1 },
    { "Va", M_FONT, 'I', NULL, NULL, 1 },       { "Nm", M_OTHER, 'B', NULL, NULL, 1 },
    { "Vt", M_FONT, 'I', NULL, NULL, 1 },       { "Bf", M_OTHER, 'R', NULL, NULL, 0 },
    { "Ef", M_OTHER, 'R', NULL, NULL, 0 },
    { "Aq", M_ENCLOSE, 'R', "<", ">", 1 },      { "Bq", M_ENCLOSE, 'R', "[", "]", 1 },
    { "Brq", M_ENCLOSE, 'R', "{", "}", 1 },     { "Dq", M_ENCLOSE, 'R', "\"", "\"", 1 },
    { "Op", M_ENCLOSE, 'R', "[", "]", 1 },      { "Pq", M_ENCLOSE, 'R', "(", ")", 1 },
    { "Ql", M_ENCLOSE, 'R', "'", "'", 1 },      { "Qq", M_ENCLOSE, 'R', "\"", "\"", 1 },
    { "Sq", M_ENCLOSE, 'R', "'", "'", 1 },      { "Ao", M_OPEN, 'R', "<", NULL, 1 },
    { "Ac", M_CLOSE, 'R', ">", NULL, 1 },       { "Bo", M_OPEN, 'R', "[", NULL, 1 },
    { "Bc", M_CLOSE, 'R', "]", NULL, 1 },       { "Bro", M_OPEN, 'R', "{", NULL, 1 },
    { "Brc", M_CLOSE, 'R', "}", NULL, 1 },      { "Do", M_OPEN, 'R', "\"", NULL, 1 },
    { "Dc", M_CLOSE, 'R', "\"", NULL, 1 },      { "Oo", M_OPEN, 'R', "[", NULL, 1 },
    { "Oc", M_CLOSE, 'R', "]", NULL, 1 },       { "Po", M_OPEN, 'R', "(", NULL, 1 },
    { "Pc", M_CLOSE, 'R', ")", NULL, 1 },       { "Qo", M_OPEN, 'R', "\"", NULL, 1 },
    { "Qc", M_CLOSE, 'R', "\"", NULL, 1 },      { "So", M_OPEN, 'R', "'", NULL, 1 },
    { "Sc", M_CLOSE, 'R', "'", NULL, 1 },       { "Ap", M_OTHER, 'R', NULL, NULL, 1 },
    { "At", M_OTHER, 'R', NULL, NULL, 1 },      { "Bsx", M_OTHER, 'R', NULL, NULL, 1 },
    { "Bx", M_OTHER, 'R', NULL, NULL, 1 },      { "Dx", M_OTHER, 'R', NULL, NULL, 1 },
    { "Eo", M_OTHER, 'R', NULL, NULL, 1 },      { "Ec", M_OTHER, 'R', NULL, NULL, 1 },
    { "Fc", M_OTHER, 'R', NULL, NULL, 1 },      { "Fn", M_OTHER, 'B', NULL, NULL, 1 },
    { "Fo", M_OTHER, 'B', NULL, NULL, 1 },      { "Fx", M_OTHER, 'R', NULL, NULL, 1 },
    { "In", M_OTHER, 'B', NULL, NULL, 1 },      { "Lk", M_OTHER, 'I', NULL, NULL, 1 },
    { "Ns", M_OTHER, 'R', NULL, NULL, 1 },      { "Nx", M_OTHER, 'R', NULL, NULL, 1 },
    { "Ox", M_OTHER, 'R', NULL, NULL, 1 },      { "Pf", M_OTHER, 'R', NULL, NULL, 1 },
    { "St", M_OTHER, 'R', NULL, NULL, 1 },      { "Ta", M_OTHER, 'R', NULL, NULL, 1 },
    { "Ux", M_OTHER, 'R', NULL, NULL, 1 },      { "Xc", M_OTHER, 'R', NULL, NULL, 1 },
    { "Xo", M_OTHER, 'R', NULL, NULL, 1 },      { "Xr", M_OTHER, 'R', NULL, NULL, 1 },
    { "Bk", M_OTHER, 'R', NULL, NULL, 0 },      { "Bd", M_OTHER, 'R', NULL, NULL, 0 },
    { "Bl", M_OTHER, 'R', NULL, NULL, 0 },      { "D1", M_OTHER, 'R', NULL, NULL, 0 },
    { "Dd", M_OTHER, 'R', NULL, NULL, 0 },      { "Dl", M_OTHER, 'R', NULL, NULL, 0 },
    { "Dt", M_OTHER, 'R', NULL, NULL, 0 },      { "Ed", M_OTHER, 'R', NULL, NULL, 0 },
    { "Ek", M_OTHER, 'R', NULL, NULL, 0 },      { "El", M_OTHER, 'R', NULL, NULL, 0 },
    { "Ex", M_OTHER, 'R', NULL, NULL, 0 },      { "It", M_OTHER, 'R', NULL, NULL, 0 },
    { "Lp", M_OTHER, 'R', NULL, NULL, 0 },      { "Nd", M_OTHER, 'R', NULL, NULL, 0 },
    { "Os", M_OTHER, 'R', NULL, NULL, 0 },      { "Pp", M_OTHER, 'R', NULL, NULL, 0 },
    { "Re", M_OTHER, 'R', NULL, NULL, 0 },      { "Rs", M_OTHER, 'R', NULL, NULL, 0 },
    { "Rv", M_OTHER, 'R', NULL, NULL, 0 },      { "Sh", M_OTHER, 'B', NULL, NULL, 0 },
    { "Sm", M_OTHER, 'R', NULL, NULL, 0 },      { "Ss", M_OTHER, 'B', NULL, NULL, 0 },
    { "Tg", M_OTHER, 'R', NULL, NULL, 0 },
};

static const struct macro *find_macro(const char *name)
{
    for (size_t i = 0; i < sizeof macros / sizeof macros[0]; i++)
        if (strcmp(macros[i].name, name) == 0)
            return &macros[i];
    return NULL;
}

// In man(7) a macro is only ever at the start of a line.
static const struct macro *callable(const struct arg *a)
{
    const struct macro *m = a->quoted || man_pages ? NULL : find_macro(a->raw);

    return m && m->callable ? m : NULL;
}

static void call(const struct macro *m, struct arg *a, int n, int first);

// A word or a mark of punctuation among a macro's arguments.
static void put_arg(const struct arg *a, int font)
{
    switch (delimiter(a)) {
    case CLOSE:
        attach = 1;
        word(a->text, 'R');
        break;
    case OPEN:
        word(a->text, 'R');
        attach = 1;
        break;
    case MIDDLE:
        word(a->text, 'R');
        break;
    default:
        word(a->text, font);
        break;
    }
}

// The words of a line up to its first macro, which is given the rest.
static void parsed(struct arg *a, int n, int font)
{
    for (int i = 0; i < n; i++) {
        const struct macro *m = callable(&a[i]);

        if (m) {
            call(m, a + i + 1, n - i - 1, 0);
            return;
        }
        put_arg(&a[i], font);
    }
}

static void font_words(const struct macro *m, struct arg *a, int n, const char *fallback)
{
    int i = 0, any = 0;
    char *flag = TEXT(T_FONT_WORDS_FLAG);

    while (i < n && delimiter(&a[i]) == OPEN)
        put_arg(&a[i++], 'R');
    for (; i < n && !callable(&a[i]); i++) {
        if (delimiter(&a[i])) {
            if (!any && fallback)
                word(fallback, m->font);
            any = 1;
            put_arg(&a[i], m->font);
            continue;
        }
        any = 1;
        if (strcmp(m->name, "Fl") == 0) {
            snprintf(flag, text_max, "-%s", a[i].text);
            word(flag, m->font);
        } else {
            word(a[i].text, m->font);
        }
    }
    if (!any && fallback)
        word(fallback, m->font);
    if (i < n)
        call(callable(&a[i]), a + i + 1, n - i - 1, 0);
}

// The number of arguments before the punctuation that closes the line, which goes after
// what a macro encloses.
static int before_closing(struct arg *a, int n)
{
    while (n > 0 && delimiter(&a[n - 1]) == CLOSE)
        n--;
    return n;
}

static void words_of(struct arg *a, int n, char *d, size_t size)
{
    size_t len = 0;

    d[0] = 0;
    for (int i = 0; i < n && len < size - 1; i++) {
        snprintf(d + len, size - len, "%s%s", len ? " " : "", a[i].text);
        len = strlen(d);
    }
}

static void text_words(const char *s, int font)
{
    char *w = TEXT(T_TEXT_WORDS_W);

    while (*s) {
        while (*s == ' ')
            s++;
        size_t n = strcspn(s, " ");

        if (!n)
            break;
        snprintf(w, text_max, "%.*s", (int)n, s);
        word(w, font);
        s += n;
    }
}

static const struct special standards[] = {
    { "-p1003.1", "IEEE Std 1003.1 (\"POSIX.1\")" },
    { "-p1003.1-88", "IEEE Std 1003.1-1988 (\"POSIX.1\")" },
    { "-p1003.1-90", "IEEE Std 1003.1-1990 (\"POSIX.1\")" },
    { "-p1003.1-96", "ISO/IEC 9945-1:1996 (\"POSIX.1\")" },
    { "-p1003.1-2001", "IEEE Std 1003.1-2001 (\"POSIX.1\")" },
    { "-p1003.1-2004", "IEEE Std 1003.1-2004 (\"POSIX.1\")" },
    { "-p1003.1-2008", "IEEE Std 1003.1-2008 (\"POSIX.1\")" },
    { "-p1003.1-2017", "IEEE Std 1003.1-2017 (\"POSIX.1\")" },
    { "-p1003.2", "IEEE Std 1003.2 (\"POSIX.2\")" },
    { "-p1003.2-92", "IEEE Std 1003.2-1992 (\"POSIX.2\")" },
    { "-isoC", "ISO/IEC 9899:1990 (\"ISO C90\")" },
    { "-isoC-99", "ISO/IEC 9899:1999 (\"ISO C99\")" },
    { "-isoC-2011", "ISO/IEC 9899:2011 (\"ISO C11\")" },
    { "-ansiC", "ANSI X3.159-1989 (\"ANSI C89\")" },
    { "-xpg4", "X/Open Portability Guide Issue 4 (\"XPG4\")" },
    { "-susv2", "Version 2 of the Single UNIX Specification (\"SUSv2\")" },
    { "-susv3", "Version 3 of the Single UNIX Specification (\"SUSv3\")" },
    { "-susv4", "Version 4 of the Single UNIX Specification (\"SUSv4\")" },
    { "-iso8802-3", "ISO/IEC 8802-3:1989" },
};

static void standard(struct arg *a, int n)
{
    if (!n)
        return;
    const char *text = a[0].text;

    for (size_t i = 0; i < sizeof standards / sizeof standards[0]; i++)
        if (strcmp(standards[i].name, a[0].raw) == 0)
            text = standards[i].text;
    text_words(text, 'R');
    parsed(a + 1, n - 1, 'R');
}

// .Ex -std and .Rv -std: the usual sentences about what a program exits with or a function returns.
static void usual_sentence(int exit_status, struct arg *a, int n)
{
    char *sentence_text = TEXT(T_USUAL_SENTENCE_SENTENCE_TEXT);
    static char names[1024];
    int count = 0;

    names[0] = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(a[i].raw, "-std") == 0)
            continue;
        append(names, sizeof names, "%s%s%s", count ? ", " : "", a[i].text,
                 exit_status ? "" : "()");
        count++;
    }
    if (!count)
        snprintf(names, sizeof names, "%s%s", page_name, exit_status ? "" : "()");
    if (exit_status)
        snprintf(sentence_text, text_max, "The %s %s 0 on success, and >0 if an error occurs.", names,
                 count > 1 ? "utilities exit" : "utility exits");
    else
        snprintf(sentence_text, text_max,
                 "The %s %s the value 0 if successful; otherwise the value -1 is returned and the global "
                 "variable errno is set to indicate the error.",
                 names, count > 1 ? "functions return" : "function returns");
    text_words(sentence_text, 'R');
    sentence = 1;
}

static void finish_tag(void)
{
    struct list *l = &lists[nlists - 1];

    tag_open = 0;
    margin = l->offset + l->width;
    if (l->type == 'o') {
        break_line();
        margin = l->offset;
    } else if (l->type == 'n') {
        margin = l->offset;
    } else if (words && col - l->offset + 1 > l->width && l->type == 't') {
        break_line();
    } else {
        pad_to(l->offset + l->width);
        if (words)
            attach = 2;
    }
}

static int list_width(const char *s)
{
    char d[256];

    if (strcmp(s, "Ds") == 0 || strcmp(s, "indent") == 0)
        return INDENT;
    if (strcmp(s, "indent-two") == 0)
        return INDENT * 2;
    char *end;
    long n = strtol(s, &end, 10);
    if (end != s && (!*end || ((*end == 'n' || *end == 'm') && !end[1])))
        return (int)n;
    decode(s, d, sizeof d);
    return columns(d) + 2;
}

static void list_begin(struct arg *a, int n)
{
    if (nlists == MAX_NEST)
        return;
    struct list *l = &lists[nlists];
    int offset = 0, w = -1;

    memset(l, 0, sizeof *l);
    l->type = 't';
    for (int i = 0; i < n; i++) {
        const char *o = a[i].raw;

        if (strcmp(o, "-tag") == 0 || strcmp(o, "-hang") == 0 || strcmp(o, "-diag") == 0)
            l->type = 't';
        else if (strcmp(o, "-bullet") == 0)
            l->type = 'b';
        else if (strcmp(o, "-dash") == 0 || strcmp(o, "-hyphen") == 0)
            l->type = 'd';
        else if (strcmp(o, "-enum") == 0)
            l->type = 'e';
        else if (strcmp(o, "-item") == 0)
            l->type = 'i';
        else if (strcmp(o, "-ohang") == 0)
            l->type = 'o';
        else if (strcmp(o, "-inset") == 0)
            l->type = 'n';
        else if (strcmp(o, "-column") == 0)
            l->type = 'c';
        else if (strcmp(o, "-compact") == 0)
            l->compact = 1;
        else if (strcmp(o, "-width") == 0 && i + 1 < n)
            w = list_width(a[++i].raw);
        else if (strcmp(o, "-offset") == 0 && i + 1 < n)
            offset = strcmp(a[++i].raw, "left") == 0 ? 0 : list_width(a[i].raw);
        else if (l->type == 'c' && l->columns < MAX_COLUMNS)
            l->column_width[l->columns++] = columns(a[i].text);
    }
    if (w < 0)
        w = l->type == 'b' || l->type == 'd' ? 2 : l->type == 'e' ? 4 : l->type == 'i' ? 0 : 8;
    l->width = w;
    l->saved_margin = margin;
    l->offset = margin + offset;
    nlists++;
    break_line();
    if (!l->compact)
        vspace();
}

static void list_item(struct arg *a, int n)
{
    if (!nlists) {
        parsed(a, n, 'R');
        return;
    }
    struct list *l = &lists[nlists - 1];
    char mark[16];

    break_line();
    if (!l->compact && l->type != 'c')
        vspace();
    l->count++;
    margin = l->offset;
    switch (l->type) {
    case 'b':
    case 'd':
    case 'e':
        start_line(l->offset);
        snprintf(mark, sizeof mark, "%s", l->type == 'b' ? "o" : l->type == 'd' ? "-" : "");
        if (l->type == 'e')
            snprintf(mark, sizeof mark, "%d.", l->count);
        word(mark, 'R');
        pad_to(l->offset + l->width);
        attach = 2;
        margin = l->offset + l->width;
        parsed(a, n, 'R');
        break;
    case 'i':
        parsed(a, n, 'R');
        break;
    case 'c': {
        int pos = l->offset, cell = 0, from = 0;

        for (int i = 0; i <= n; i++) {
            if (i < n && !(strcmp(a[i].raw, "Ta") == 0 && !a[i].quoted))
                continue;
            if (cell)
                pad_to(pos > col + 1 ? pos : col + 1);
            else
                start_line(pos);
            attach = 2;
            margin = pos;
            parsed(a + from, i - from, 'R');
            pos += (cell < l->columns ? l->column_width[cell] : 8) + 1;
            cell++;
            from = i + 1;
        }
        margin = l->offset;
        break;
    }
    default:
        start_line(l->offset);
        if (n && strcmp(a[n - 1].raw, "Xo") == 0) {
            parsed(a, n - 1, l->type == 't' ? 'R' : 'B');
            tag_open = 1;
            return;
        }
        parsed(a, n, 'R');
        finish_tag();
        break;
    }
}

static void list_end(void)
{
    break_line();
    if (!nlists)
        return;
    margin = lists[--nlists].saved_margin;
    tag_open = 0;
}

static void block_begin(struct arg *a, int n)
{
    int offset = 0, literal = 0, compact = 0;

    for (int i = 0; i < n; i++) {
        const char *o = a[i].raw;

        if (strcmp(o, "-literal") == 0 || strcmp(o, "-unfilled") == 0)
            literal = 1;
        else if (strcmp(o, "-compact") == 0)
            compact = 1;
        else if (strcmp(o, "-offset") == 0 && i + 1 < n)
            offset = strcmp(a[++i].raw, "left") == 0 ? 0 : list_width(a[i].raw);
    }
    break_line();
    if (!compact)
        vspace();
    if (nblocks < MAX_NEST)
        blocks[nblocks++] = (struct block){ margin, nofill };
    margin += offset;
    nofill = literal;
}

static void block_end(void)
{
    break_line();
    if (!nblocks)
        return;
    nblocks--;
    margin = blocks[nblocks].saved_margin;
    nofill = blocks[nblocks].saved_nofill;
}

static void heading_line(struct arg *a, int n, int at, int section_heading)
{
    break_line();
    after_heading = 0;
    want_blank = 1;
    nlists = nblocks = 0;
    nofill = 0;
    margin = at;
    parsed(a, n, 'B');
    break_line();
    margin = BODY;
    after_heading = 1;
    if (section_heading)
        words_of(a, n, heading, sizeof heading);
}

static void reference_part(const char *name, struct arg *a, int n)
{
    char *text = TEXT(T_REFERENCE_PART_TEXT);
    const char *comma = reference[0] ? ", " : "";

    words_of(a, n, text, text_max);
    if (strcmp(name, "%A") == 0) {
        append(reference, text_max, "%s%s", reference_authors ? " and " : "", text);
        reference_authors++;
    } else if (strcmp(name, "%T") == 0) {
        append(reference, text_max, "%s\"%s\"", comma, text);
    } else {
        append(reference, text_max, "%s%s", comma, text);
    }
}

static void synopsis_name(struct arg *a, int n)
{
    const char *name = page_name;

    for (int i = 0; i < n; i++)
        if (!delimiter(&a[i]) && !callable(&a[i])) {
            name = a[i].text;
            break;
        }
    break_line();
    if (synopsis_names++)
        want_blank = 1;
    margin = BODY + columns(name) + 1;
    start_line(BODY);
}

static void call(const struct macro *m, struct arg *a, int n, int first)
{
    const char *name = m->name;
    int end;

    switch (m->kind) {
    case M_FONT:
        font_words(m, a, n, m->open);
        return;
    case M_ENCLOSE:
        end = before_closing(a, n);
        word(m->open, 'R');
        attach = 1;
        // An option in a synopsis is kept on one line, as mandoc does, and so is a literal.
        int kept = strcmp(heading, "SYNOPSIS") == 0 || strcmp(name, "Ql") == 0;

        keep += kept;
        parsed(a, end, 'R');
        attach = 1;
        word(m->close, 'R');
        keep -= kept;
        for (int i = end; i < n; i++)
            put_arg(&a[i], 'R');
        return;
    case M_OPEN:
        word(m->open, 'R');
        attach = 1;
        parsed(a, n, 'R');
        return;
    case M_CLOSE:
        attach = 1;
        word(m->open, 'R');
        parsed(a, n, 'R');
        return;
    }

    if (strcmp(name, "Nm") == 0) {
        if (!*page_name)
            for (int i = 0; i < n; i++)
                if (!delimiter(&a[i]) && !callable(&a[i])) {
                    snprintf(page_name, sizeof page_name, "%s", a[i].text);
                    break;
                }
        if (first && strcmp(heading, "SYNOPSIS") == 0 && !nlists)
            synopsis_name(a, n);
        font_words(m, a, n, page_name);
    } else if (strcmp(name, "Xr") == 0) {
        char *ref = TEXT(T_CALL_REF);
        int used = 0;

        if (n && !callable(&a[0]) && !delimiter(&a[0])) {
            used = 1;
            if (n > 1 && !callable(&a[1]) && !delimiter(&a[1])) {
                snprintf(ref, text_max, "%s(%s)", a[0].text, a[1].text);
                used = 2;
            } else {
                snprintf(ref, text_max, "%s", a[0].text);
            }
            word(ref, 'R');
        }
        parsed(a + used, n - used, 'R');
    } else if (strcmp(name, "Ns") == 0) {
        attach = 1;
        parsed(a, n, 'R');
    } else if (strcmp(name, "Pf") == 0) {
        if (n) {
            word(a[0].text, 'R');
            attach = 1;
        }
        parsed(a + (n > 0), n - (n > 0), 'R');
    } else if (strcmp(name, "Ap") == 0) {
        attach = 1;
        word("'", 'R');
        attach = 1;
        parsed(a, n, 'R');
    } else if (strcmp(name, "Ta") == 0) {
        parsed(a, n, 'R');
    } else if (strcmp(name, "Eo") == 0) {
        if (n) {
            word(a[0].text, 'R');
            attach = 1;
        }
        parsed(a + (n > 0), n - (n > 0), 'R');
    } else if (strcmp(name, "Ec") == 0) {
        attach = 1;
        if (n)
            word(a[0].text, 'R');
        parsed(a + (n > 0), n - (n > 0), 'R');
    } else if (strcmp(name, "St") == 0) {
        standard(a, n);
    } else if (strcmp(name, "Ux") == 0 || strcmp(name, "Bx") == 0 || strcmp(name, "At") == 0 ||
               strcmp(name, "Bsx") == 0 || strcmp(name, "Fx") == 0 || strcmp(name, "Nx") == 0 ||
               strcmp(name, "Ox") == 0 || strcmp(name, "Dx") == 0) {
        static const struct special systems[] = { { "Ux", "UNIX" },   { "Bx", "BSD" },    { "At", "AT&T UNIX" },
                                                  { "Bsx", "BSD/OS" }, { "Fx", "FreeBSD" }, { "Nx", "NetBSD" },
                                                  { "Ox", "OpenBSD" }, { "Dx", "DragonFly" } };
        char *text = TEXT(T_CALL_TEXT);
        int used = n && !callable(&a[0]) && !delimiter(&a[0]) && strcmp(name, "Ux") != 0;

        for (size_t i = 0; i < sizeof systems / sizeof systems[0]; i++)
            if (strcmp(systems[i].name, name) == 0)
                snprintf(text, text_max, "%s%s%s", systems[i].text, used ? " " : "", used ? a[0].text : "");
        text_words(text, 'R');
        parsed(a + used, n - used, 'R');
    } else if (strcmp(name, "Fn") == 0) {
        char *call_text = TEXT(T_CALL_CALL_TEXT);
        int end = before_closing(a, n);

        if (!end)
            return;
        snprintf(call_text, text_max, "%s", a[0].text);
        word(call_text, 'B');
        attach = 1;
        word("(", 'R');
        for (int i = 1; i < end; i++) {
            attach = 1;
            word(a[i].text, 'I');
            if (i + 1 < end) {
                attach = 1;
                word(",", 'R');
            }
        }
        attach = 1;
        word(")", 'R');
        for (int i = end; i < n; i++)
            put_arg(&a[i], 'R');
    } else if (strcmp(name, "Fo") == 0) {
        if (n)
            word(a[0].text, 'B');
        attach = 1;
        word("(", 'R');
        function_args = 0;
    } else if (strcmp(name, "Fc") == 0) {
        attach = 1;
        word(")", 'R');
        function_args = -1;
        parsed(a, n, 'R');
    } else if (strcmp(name, "In") == 0) {
        char *include = TEXT(T_CALL_INCLUDE);

        snprintf(include, text_max, "#include <%s>", n ? a[0].text : "");
        text_words(include, 'B');
        parsed(a + (n > 0), n - (n > 0), 'R');
    } else if (strcmp(name, "Lk") == 0) {
        int end = before_closing(a, n);

        if (end > 1) {
            char *text = TEXT(T_CALL_TEXT2);

            words_of(a + 1, end - 1, text, text_max);
            text_words(text, 'R');
            attach = 1;
            word(":", 'R');
        }
        if (end)
            word(a[0].text, 'I');
        for (int i = end; i < n; i++)
            put_arg(&a[i], 'R');
    } else if (strcmp(name, "Xo") == 0) {
        parsed(a, n, 'R');
    } else if (strcmp(name, "Xc") == 0) {
        if (tag_open && nlists)
            finish_tag();
        parsed(a, n, 'R');
    }
}

// A line that begins with a macro.
static void macro_line(const char *name, const char *rest)
{
    struct arg a[MAX_ARGS];
    const struct macro *m = find_macro(name);
    int columns_list = strcmp(name, "It") == 0 && nlists && lists[nlists - 1].type == 'c';
    int n = split_args(rest, a, columns_list);

    if (name[0] == '%' && in_reference) {
        reference_part(name, a, n);
        return;
    }
    if (!m) {
        warn_page("not formatted: .", name);
        return;
    }
    if (function_args >= 0 && strcmp(name, "Fa") == 0) {
        if (function_args++) {
            attach = 1;
            word(",", 'R');
        }
        attach = function_args > 1 ? 0 : 1;
        for (int i = 0; i < n; i++)
            word(a[i].text, 'I');
        return;
    }
    if (m->callable) {
        call(m, a, n, 1);
    } else if (strcmp(name, "Dd") == 0) {
        char d[sizeof date];

        words_of(a, n, d, sizeof d);
        // $Mdocdate: ... $ as some keep it up to date
        if (strncmp(d, "$Mdocdate: ", 11) == 0) {
            memmove(d, d + 11, strlen(d + 11) + 1);
            char *dollar = strrchr(d, '$');
            if (dollar)
                *dollar = 0;
            while (*d && d[strlen(d) - 1] == ' ')
                d[strlen(d) - 1] = 0;
        }
        snprintf(date, sizeof date, "%s", d);
    } else if (strcmp(name, "Dt") == 0) {
        snprintf(title, sizeof title, "%s", n > 0 ? a[0].text : "");
        snprintf(section, sizeof section, "%s", n > 1 ? a[1].text : "");
    } else if (strcmp(name, "Os") == 0) {
        words_of(a, n, os, sizeof os);
    } else if (strcmp(name, "Sh") == 0) {
        heading_line(a, n, 0, 1);
        synopsis_names = 0;
    } else if (strcmp(name, "Ss") == 0) {
        heading_line(a, n, SUBHEAD, 0);
    } else if (strcmp(name, "Pp") == 0 || strcmp(name, "Lp") == 0) {
        vspace();
    } else if (strcmp(name, "Nd") == 0) {
        word("-", 'R');
        parsed(a, n, 'R');
    } else if (strcmp(name, "Bl") == 0) {
        list_begin(a, n);
    } else if (strcmp(name, "El") == 0) {
        list_end();
    } else if (strcmp(name, "It") == 0) {
        list_item(a, n);
    } else if (strcmp(name, "Bd") == 0) {
        block_begin(a, n);
    } else if (strcmp(name, "Ed") == 0) {
        block_end();
    } else if (strcmp(name, "Dl") == 0 || strcmp(name, "D1") == 0) {
        int saved = margin, saved_nofill = nofill;

        break_line();
        margin += INDENT;
        nofill = strcmp(name, "Dl") == 0;
        parsed(a, n, 'R');
        break_line();
        margin = saved;
        nofill = saved_nofill;
    } else if (strcmp(name, "Ex") == 0 || strcmp(name, "Rv") == 0) {
        usual_sentence(name[0] == 'E', a, n);
    } else if (strcmp(name, "Rs") == 0) {
        in_reference = 1;
        reference[0] = 0;
        reference_authors = 0;
    } else if (strcmp(name, "Re") == 0) {
        if (in_reference && reference[0]) {
            vspace();
            append(reference, text_max, ".");
            text_words(reference, 'R');
            break_line();
        }
        in_reference = 0;
    } else if (strcmp(name, "Bf") == 0) {
        const char *f = n ? a[0].raw : "";

        break_line();
        text_font = strcmp(f, "-emphasis") == 0 || strcmp(f, "Em") == 0 ? 'I'
                    : strcmp(f, "-symbolic") == 0 || strcmp(f, "Sy") == 0 ? 'B'
                                                                            : 'R';
    } else if (strcmp(name, "Ef") == 0) {
        break_line();
        text_font = 'R';
    } else if (strcmp(name, "Sm") == 0) {
        spacing = n ? strcmp(a[0].raw, "off") != 0 : !spacing;
    }
}

static int centre_lines;  // .ce

// A line of text, filled into the lines around it unless in a literal display.
static void text_line(const char *s)
{
    char *d = TEXT(T_TEXT_LINE_D);
    int font = next_font ? next_font : 'R';

    next_font = 0;
    if (centre_lines > 0 && *s) {
        int room;

        centre_lines--;
        break_line();
        decode(s, d, text_max);
        room = width - margin - columns(d);
        start_line(margin + (room > 0 ? room / 2 : 0));
        word(d, font);
        break_line();
        return;
    }
    if (!*s) {
        if (nofill) {
            break_line();
            start_line(0);
            emit("\n");
            written++;
        } else {
            vspace();
        }
        return;
    }
    if (nofill) {
        char *line = TEXT(T_TEXT_LINE_LINE);
        size_t n = 0;
        int at = 0;

        // spaces and tabs kept as they are, the tabs every 8 columns from the margin
        for (; *s && n < text_max - 9; s++) {
            if (*s == '\t') {
                do
                    line[n++] = NBSP;
                while (++at % 8);
            } else {
                line[n++] = *s == ' ' ? NBSP : *s;
                if ((*s & 0xc0) != 0x80)
                    at++;
            }
        }
        line[n] = 0;
        decode(line, d, text_max);
        word(d, font);
        return;
    }
    if (*s == ' ' || *s == '\t') {
        // as in roff, the line begins anew, and as far in as the blanks go
        int in = 0;

        break_line();
        for (; *s == ' ' || *s == '\t'; s++)
            in = *s == '\t' ? (in / 8 + 1) * 8 : in + 1;
        if (*s)
            start_line(margin + (in < width / 2 ? in : width / 2));
    }
    while (*s) {
        char *w = TEXT(T_TEXT_LINE_W);
        size_t n = 0;

        while (*s == ' ' || *s == '\t')
            s++;
        while (*s && *s != ' ' && *s != '\t' && n < text_max - 2) {
            if (*s == '\\' && s[1]) {
                if (s[1] == '"')
                    break;
                w[n++] = *s++;
            }
            w[n++] = *s++;
        }
        w[n] = 0;
        if (s[0] == '\\' && s[1] == '"')
            s += strlen(s);
        if (!n)
            continue;
        decode(w, d, text_max);
        // a font change on its own lasts into the next word, which decode marks
        if (columns(d))
            word(d, font);
    }
}

// Words that may change font within them, as man(7)'s .BR makes: they are split at their
// spaces, and each begins in the font the last one ended in.
static void marked_words(const char *s, int font)
{
    char *w = TEXT(T_MARKED_WORDS_W);
    int f = font;

    while (*s) {
        size_t n = 0;

        while (*s == ' ')
            s++;
        if (f != font) {
            w[n++] = FONT;
            w[n++] = (char)f;
        }
        while (*s && *s != ' ' && n < text_max - 3) {
            if (*s == FONT && s[1]) {
                f = s[1];
                w[n++] = *s++;
            }
            w[n++] = *s++;
        }
        w[n] = 0;
        if (columns(w))
            word(w, font);
    }
}

// ---- roff's numbers and conditions

// The basic units in one of a unit, or 0 if c is not one.
static double unit_size(int c)
{
    switch (c) {
    case 'i':
        return 240;
    case 'c':
        return 240 / 2.54;
    case 'P':
    case 'v':
        return 40;
    case 'p':
        return 240 / 72.0;
    case 'm':
    case 'n':
        return 24;
    case 'M':
        return 0.24;
    case 'u':
        return 1;
    }
    return 0;
}

static long expression(const char **sp, int unit);

// A number, a register, a width or an expression in parentheses; *sp is left where it was if
// there is none.
static long operand(const char **sp, int unit)
{
    const char *s = *sp;
    char name[32];
    long v = 0;
    int negative = 0;

    for (; *s == '-' || *s == '+'; s++)
        negative ^= *s == '-';
    if (*s == '(') {
        s++;
        v = expression(&s, unit);
        if (*s == ')')
            s++;
    } else if (s[0] == '\\' && s[1] == 'n') {
        s += 2;
        if (*s == '+' || *s == '-')
            s++;
        s = escape_name(s, name, sizeof name);
        v = register_value(name);
        if (unit_size(*s))
            s++;
    } else if (s[0] == '\\' && s[1] == 'w' && s[2]) {
        char quote = s[2], text[256], d[256];
        size_t k = 0;

        for (s += 3; *s && *s != quote; s++)
            if (k < sizeof text - 1)
                text[k++] = *s;
        text[k] = 0;
        if (*s)
            s++;
        decode(text, d, sizeof d);
        v = columns(d) * 24L;
        if (unit_size(*s))
            s++;
    } else if (isdigit((unsigned char)*s) || (*s == '.' && isdigit((unsigned char)s[1]))) {
        double x = 0, place = 0, size;

        for (; isdigit((unsigned char)*s) || (*s == '.' && !place); s++) {
            if (*s == '.')
                place = 1;
            else if (place)
                x += (*s - '0') * (place /= 10);
            else
                x = x * 10 + (*s - '0');
        }
        size = unit_size(*s);
        if (size)
            s++;
        else
            size = unit_size(unit);
        v = (long)(x * size + 0.5);
    } else {
        return 0;
    }
    *sp = s;
    return negative ? -v : v;
}

// An expression of roff's, worked out from left to right as roff does, in basic units; numbers
// with no unit are in the unit given.
static long expression(const char **sp, int unit)
{
    static const char *const ops[] = { "<=", ">=", "==", "<?", ">?", "<", ">", "=", "+", "-", "*", "/", "%", "&", ":" };
    long v = operand(sp, unit);

    for (;;) {
        const char *op = NULL, *s, *before;

        for (size_t i = 0; i < sizeof ops / sizeof ops[0] && !op; i++)
            if (strncmp(*sp, ops[i], strlen(ops[i])) == 0)
                op = ops[i];
        if (!op)
            return v;
        s = before = *sp + strlen(op);
        long r = operand(&s, unit);

        if (s == before)
            return v;
        *sp = s;
        if (strcmp(op, "<=") == 0)
            v = v <= r;
        else if (strcmp(op, ">=") == 0)
            v = v >= r;
        else if (strcmp(op, "==") == 0 || strcmp(op, "=") == 0)
            v = v == r;
        else if (strcmp(op, "<?") == 0)
            v = v < r ? v : r;
        else if (strcmp(op, ">?") == 0)
            v = v > r ? v : r;
        else if (strcmp(op, "<") == 0)
            v = v < r;
        else if (strcmp(op, ">") == 0)
            v = v > r;
        else if (strcmp(op, "+") == 0)
            v += r;
        else if (strcmp(op, "-") == 0)
            v -= r;
        else if (strcmp(op, "*") == 0)
            v *= r;
        else if (strcmp(op, "/") == 0)
            v = r ? v / r : 0;
        else if (strcmp(op, "%") == 0)
            v = r ? v % r : 0;
        else if (strcmp(op, "&") == 0)
            v = v > 0 && r > 0;
        else
            v = v > 0 || r > 0;
    }
}

// A distance as .TP, .RS or .in is given one, in characters, or none if there is no number.
static int distance(const char *raw, int none)
{
    const char *s = raw;
    long u = expression(&s, 'n');

    if (s == raw)
        return none;
    return (int)((u + (u < 0 ? -12 : 12)) / 24);
}

static const char *const man_macros[] = { "TH", "SH", "SS", "PP", "LP", "P",  "TP", "TQ", "IP", "HP", "RS", "RE",
                                          "B",  "I",  "SM", "SB", "BI", "BR", "IB", "IR", "RB", "RI", "EX", "EE",
                                          "UR", "UE", "MT", "ME", "SY", "YS", "OP", "MR", "DT", "PD", "UC", "AT",
                                          "R",  "URL", "MTO" };

static int is_man_macro(const char *name)
{
    for (size_t i = 0; i < sizeof man_macros / sizeof man_macros[0]; i++)
        if (strcmp(man_macros[i], name) == 0)
            return 1;
    return 0;
}

// Whether the condition at the start of a .if or .ie holds, as it would for roff writing to a
// terminal; *sp is moved past it.
static int condition(const char **sp)
{
    const char *s = *sp;
    int not = 0, holds = 0;

    while (*s == ' ' || *s == '\t')
        s++;
    for (; *s == '!'; s++)
        not = !not;
    if (*s && strchr("ntoev", *s) && (!s[1] || s[1] == ' ' || s[1] == '\t' || s[1] == '\\')) {
        holds = *s == 'n' || *s == 'o';
        s++;
    } else if (*s && strchr("drmcFS", *s) && (s[1] == ' ' || s[1] == '\t')) {
        char kind = *s, name[32];
        size_t k = 0;

        for (s++; *s == ' ' || *s == '\t'; s++)
            ;
        while (*s && *s != ' ' && *s != '\t' && k < sizeof name - 1)
            name[k++] = *s++;
        name[k] = 0;
        if (kind == 'd')
            holds = find_defined(strings, nstrings, name) || find_defined(user_macros, nuser_macros, name) ||
                    is_man_macro(name) || find_macro(name);
        else if (kind == 'r')
            holds = find_register(name) != NULL;
        else
            holds = kind == 'c';
    } else if (*s && !isalnum((unsigned char)*s) && !strchr("(+-.|\\", *s)) {
        // 'one'two': whether two strings are the same
        static char one[256], two[256], a[256], b[256];
        char quote = *s++;
        size_t k = 0;

        for (; *s && *s != quote; s++)
            if (k < sizeof one - 1)
                one[k++] = *s;
        one[k] = 0;
        if (*s)
            s++;
        for (k = 0; *s && *s != quote; s++)
            if (k < sizeof two - 1)
                two[k++] = *s;
        two[k] = 0;
        if (*s)
            s++;
        plain(one, a, sizeof a);
        plain(two, b, sizeof b);
        holds = strcmp(a, b) == 0;
    } else {
        holds = expression(&s, 'u') > 0;
    }
    *sp = s;
    return holds != not;
}

// ---- man(7)

static void man_reset(void)
{
    man_base = BODY;
    man_indent = INDENT;
    man_insets = 0;
    man_tag = 0;
    next_font = 0;
}

static void man_paragraph(void)
{
    break_line();
    if (!compact)
        vspace();
    margin = man_base;
}

// The indent .TP, .IP or .HP was given, if it was given one, is kept for those that follow.
static void man_set_indent(int given, const struct arg *a)
{
    int w = given ? distance(a->raw, -1) : -1;

    if (w >= 0)
        man_indent = w < width / 2 ? w : width / 2;
}

// The tag of a .TP or .IP is done: what follows goes beside it if there is room.
static void man_finish_tag(void)
{
    int at = man_base + man_indent;

    man_tag = 0;
    margin = at;
    if (!words)
        return;
    if (col + 1 > at) {
        break_line();
    } else {
        pad_to(at);
        attach = 2;
    }
}

static void man_macro_line(const char *name, const char *rest)
{
    struct arg a[MAX_ARGS];
    int n = split_args(rest, a, 0);
    char *text = TEXT(T_MAN_MACRO_LINE_TEXT);

    if (strcmp(name, "TH") == 0) {
        char *fields[] = { title, section, date, os, volume_text };
        size_t sizes[] = { sizeof title, sizeof section, sizeof date, sizeof os, sizeof volume_text };

        for (int i = 0; i < 5; i++)
            plain(i < n ? a[i].raw : "", fields[i], sizes[i]);
    } else if (strcmp(name, "SH") == 0 || strcmp(name, "SS") == 0) {
        man_reset();
        if (n)
            heading_line(a, n, name[1] == 'H' ? 0 : SUBHEAD, name[1] == 'H');
        else
            next_heading = name[1];
    } else if (strcmp(name, "PP") == 0 || strcmp(name, "LP") == 0 || strcmp(name, "P") == 0) {
        man_paragraph();
        man_indent = INDENT;
    } else if (strcmp(name, "TP") == 0) {
        man_paragraph();
        man_set_indent(n > 0, a);
        man_tag = 1;
    } else if (strcmp(name, "TQ") == 0) {
        break_line();
        margin = man_base;
        man_tag = 1;
    } else if (strcmp(name, "IP") == 0) {
        man_paragraph();
        man_set_indent(n > 1, a + 1);
        if (n && columns(a[0].text)) {
            marked_words(a[0].text, 'R');
            man_finish_tag();
        } else {
            margin = man_base + man_indent;
        }
    } else if (strcmp(name, "HP") == 0) {
        man_paragraph();
        man_set_indent(n > 0, a);
        start_line(man_base);
        margin = man_base + man_indent;
    } else if (strcmp(name, "RS") == 0) {
        int w = n ? distance(a[0].raw, -1) : -1;

        break_line();
        if (man_insets < MAX_NEST) {
            man_saved[man_insets][0] = man_base;
            man_saved[man_insets][1] = man_indent;
            man_insets++;
        }
        man_base += w >= 0 ? w : man_indent;
        if (man_base > width / 2)
            man_base = width / 2;
        man_indent = INDENT;
        margin = man_base;
    } else if (strcmp(name, "RE") == 0) {
        // .RE N goes back to the Nth level, where the first is that of no .RS at all
        int to = n ? atoi(a[0].raw) - 1 : man_insets - 1;

        break_line();
        while (man_insets > (to > 0 ? to : 0)) {
            man_insets--;
            man_base = man_saved[man_insets][0];
            man_indent = man_saved[man_insets][1];
        }
        margin = man_base;
    } else if (strcmp(name, "B") == 0 || strcmp(name, "I") == 0 || strcmp(name, "SM") == 0 ||
               strcmp(name, "SB") == 0 || strcmp(name, "R") == 0) {
        int font = name[0] == 'I' ? 'I' : name[0] == 'B' || name[1] == 'B' ? 'B' : 'R';

        if (!n)
            next_font = font;
        for (int i = 0; i < n; i++)
            marked_words(a[i].text, font);
    } else if (strlen(name) == 2 && strchr("BIR", name[0]) && strchr("BIR", name[1])) {
        // .BR and the like: the words in two fonts by turns, with nothing between them
        text[0] = 0;
        for (int i = 0; i < n; i++)
            append(text, text_max, "%c%c%s", FONT, name[i % 2], a[i].text);
        marked_words(text, name[0]);
    } else if (strcmp(name, "MR") == 0) {
        // a reference to another page: .MR name section [punctuation]
        snprintf(text, text_max, "%c%c%s%c%c(%s)%s", FONT, 'I', n ? a[0].text : "", FONT, 'R',
                 n > 1 ? a[1].text : "", n > 2 ? a[2].text : "");
        marked_words(text, 'I');
    } else if (strcmp(name, "EX") == 0 || strcmp(name, "EE") == 0) {
        break_line();
        nofill = name[1] == 'X';
    } else if (strcmp(name, "UR") == 0 || strcmp(name, "MT") == 0) {
        snprintf(link_target, sizeof link_target, "%s", n ? a[0].text : "");
    } else if (strcmp(name, "URL") == 0 || strcmp(name, "MTO") == 0) {
        // www.tmac's: .URL address [text [punctuation]]
        if (n > 1 && columns(a[1].text))
            marked_words(a[1].text, 'R');
        text[0] = 0;
        append(text, text_max, "<%s>%s", n ? a[0].text : "", n > 2 ? a[2].text : "");
        word(text, 'R');
    } else if (strcmp(name, "UE") == 0 || strcmp(name, "ME") == 0) {
        text[0] = 0;
        append(text, text_max, "<%s>", link_target);
        word(text, 'R');
        if (n) {
            attach = 1;
            marked_words(a[0].text, 'R');
        }
    } else if (strcmp(name, "SY") == 0) {
        vspace();
        start_line(man_base);
        if (n)
            word(a[0].text, 'B');
        margin = man_base + (n ? columns(a[0].text) + 1 : 0);
    } else if (strcmp(name, "YS") == 0) {
        break_line();
        margin = man_base;
    } else if (strcmp(name, "OP") == 0) {
        word("[", 'R');
        attach = 1;
        keep++;
        if (n)
            word(a[0].text, 'B');
        if (n > 1)
            word(a[1].text, 'I');
        attach = 1;
        word("]", 'R');
        keep--;
    } else if (strcmp(name, "PD") == 0) {
        compact = n && distance(a[0].raw, 1) == 0;
    } else if (strcmp(name, "DT") != 0 && strcmp(name, "UC") != 0 && strcmp(name, "AT") != 0) {
        warn_page("not formatted: .", name);
    }
}

// ---- tbl's tables, from .TS to .TE

#define MAX_CELLS 12
#define MAX_ROWS 256
#define MAX_FORMATS 32
#define CELL_RULE '\004'  // a cell that is a line across it, followed by - or =

struct table_format {
    char key[MAX_CELLS];  // l, r, c, n, a; s for a cell taken by the one to its left; ^, _, =
    char font[MAX_CELLS];
    int count;
};

struct table_row {
    char *cell[MAX_CELLS];
    int format;
    char rule;  // - or = for a row that is a line across the table
};

static int table_stage;  // 0: no table; 1: its options; 2: its formats; 3: its rows; 4: in T{ T}
static char table_tab;
static int table_box, table_centre;
static struct table_format table_formats[MAX_FORMATS];
static int table_nformats, table_group, table_group_row;  // the formats since the last .T&
static struct table_row *table_rows;
static int table_nrows, table_cell;
static char *table_block;

static void table_free_rows(void)
{
    for (int r = 0; table_rows && r <= table_nrows && r < MAX_ROWS; r++)
        for (int c = 0; c < MAX_CELLS; c++) {
            free(table_rows[r].cell[c]);
            table_rows[r].cell[c] = NULL;
        }
    table_nrows = table_cell = 0;
}

static void table_end(void)
{
    table_free_rows();
    free(table_rows);
    free(table_block);
    table_rows = NULL;
    table_block = NULL;
    table_stage = 0;
}

static void table_begin(void)
{
    break_line();
    table_end();
    table_rows = calloc(MAX_ROWS, sizeof *table_rows);
    table_stage = table_rows ? 1 : 0;
    table_tab = '\t';
    table_box = table_centre = 0;
    table_nformats = table_group = table_group_row = 0;
}

// A line of formats, such as "l lb r." or "c s s, l l l.", which may end the formats.
static void table_format_line(const char *s)
{
    struct table_format *f = NULL;

    for (; *s; s++) {
        int c = tolower((unsigned char)*s);

        if (!f && strchr("lrcnas^_-=", c)) {
            if (table_nformats == MAX_FORMATS)
                return;
            f = &table_formats[table_nformats++];
            f->count = 0;
        }
        if (strchr("lrcnas^_-=", c) && f) {
            if (f->count < MAX_CELLS) {
                f->key[f->count] = (char)(c == '-' ? '_' : c);
                f->font[f->count++] = 'R';
            }
        } else if ((c == 'b' || c == 'i') && f && f->count) {
            f->font[f->count - 1] = (char)toupper(c);
        } else if (c == 'f' && f && f->count && s[1]) {
            char name[4] = { 0 };

            if (s[1] == '(' && s[2] && s[3]) {
                name[0] = s[2];
                name[1] = s[3];
                s += 3;
            } else {
                name[0] = *++s;
            }
            f->font[f->count - 1] = (char)font_of(name);
        } else if ((c == 'w' || c == 'p' || c == 'v') && s[1] == '(') {
            while (s[1] && *s != ')')
                s++;
        } else if (c == ',') {
            f = NULL;
        } else if (c == '.') {
            table_stage = 3;
            return;
        }
    }
}

static void table_options(const char *s)
{
    for (; *s; s++) {
        if (strncasecmp(s, "tab(", 4) == 0 && s[4]) {
            table_tab = s[4];
            s += 4;
        } else if (strncasecmp(s, "box", 3) == 0 || strncasecmp(s, "allbox", 6) == 0 || strncasecmp(s, "frame", 5) == 0) {
            table_box = tolower((unsigned char)*s) == 'a' ? 2 : 1;
        } else if (strncasecmp(s, "doublebox", 9) == 0 || strncasecmp(s, "doubleframe", 11) == 0) {
            table_box = 1;
        } else if (strncasecmp(s, "center", 6) == 0 || strncasecmp(s, "centre", 6) == 0) {
            table_centre = 1;
        }
        while (isalpha((unsigned char)*s) && isalpha((unsigned char)s[1]))
            s++;
    }
}

static const struct table_format *row_format(const struct table_row *row)
{
    static const struct table_format none = { { 'l' }, { 'R' }, 1 };

    return row->format >= 0 && row->format < table_nformats ? &table_formats[row->format] : &none;
}

static char key_of(const struct table_format *f, int c)
{
    return c < f->count ? f->key[c] : 'l';
}

// The cells of a row from the cell given on, split at the tab character; a cell of T{ goes on
// in the lines up to T}.
static void table_cells(const char *s, int from)
{
    char *d = TEXT(T_TABLE_CELLS_D);
    char *raw = TEXT(T_TABLE_CELLS_RAW);
    struct table_row *row = &table_rows[table_nrows];

    for (int c = from; c < MAX_CELLS; c++) {
        size_t n = 0;

        while (*s && *s != table_tab && n < text_max - 1)
            raw[n++] = *s++;
        raw[n] = 0;
        if (strcmp(raw, "T{") == 0) {
            table_stage = 4;
            table_cell = c;
            free(table_block);
            table_block = strdup("");
            return;
        }
        if (strcmp(raw, "_") == 0 || strcmp(raw, "=") == 0 || strcmp(raw, "\\_") == 0) {
            d[0] = CELL_RULE;
            d[1] = raw[0] == '=' ? '=' : '-';
            d[2] = 0;
        } else if (strcmp(raw, "\\^") == 0) {
            d[0] = 0;
        } else {
            const struct table_format *f = row_format(row);
            char font = c < f->count ? f->font[c] : 'R';
            int saved = text_font;

            text_font = font;
            decode(raw, d, text_max);
            text_font = saved;
        }
        free(row->cell[c]);
        row->cell[c] = strdup(d);
        if (!*s)
            break;
        s++;
    }
    if (table_nrows < MAX_ROWS - 1)
        table_nrows++;
}

static void table_new_row(void)
{
    struct table_row *row = &table_rows[table_nrows];
    int group = table_nformats - table_group, at = table_nrows - table_group_row;

    row->format = group > 0 ? table_group + (at < group ? at : group - 1) : -1;
    row->rule = 0;
}

static int longest_word(const char *s)
{
    int longest = 0, n = 0;

    for (;; s++) {
        if (!*s || *s == ' ') {
            longest = n > longest ? n : longest;
            n = 0;
            if (!*s)
                return longest;
        } else if (*s == FONT && s[1]) {
            s++;
        } else if (*s != ZERO && (*s & 0xc0) != 0x80) {
            n++;
        }
    }
}

// The kth line of a cell's text filled to w columns, into out, beginning with the font that
// is in force there; returns how many lines the text takes. A word wider than the column is
// broken where it reaches the edge.
static int fill_cell(const char *text, int w, int k, char *out, size_t size)
{
    int line = 0, used = 0, font = 'R';
    size_t n = 0;

    out[0] = 0;
    while (*text) {
        while (*text == ' ')
            text++;
        if (!*text)
            break;
        const char *start = text;
        int starting_font = font, cols = 0;

        for (; *text && *text != ' '; text++) {
            if (*text == FONT && text[1]) {
                font = *++text;
            } else if (*text != ZERO && (*text & 0xc0) != 0x80) {
                if (cols == w)
                    break;
                cols++;
            }
        }
        if (used && used + 1 + cols > w) {
            line++;
            used = 0;
        }
        if (line == k && n + (size_t)(text - start) + 4 < size) {
            if (!used) {
                out[n++] = FONT;
                out[n++] = (char)starting_font;
            } else {
                out[n++] = ' ';
            }
            memcpy(out + n, start, (size_t)(text - start));
            n += (size_t)(text - start);
        }
        used += (used ? 1 : 0) + cols;
    }
    out[n] = 0;
    return line + 1;
}

static void table_rule(int at, int length, char c)
{
    char *rule = TEXT(T_TABLE_RULE_RULE);
    int n = length < (int)text_max - 1 ? length : (int)text_max - 1;

    memset(rule, c, (size_t)n);
    rule[n] = 0;
    break_line();
    start_line(at);
    word(rule, 'R');
    break_line();
}

// Writes the rows read so far. A column is as wide as its widest cell if there is room; if not,
// it has room for its longest word, and a share of what is left that goes with how much more
// it would take, and its cells are filled to that.
static void table_flush(void)
{
    char *line = TEXT(T_TABLE_FLUSH_LINE);
    char *part = TEXT(T_TABLE_FLUSH_PART);
    int widths[MAX_CELLS] = { 0 }, least[MAX_CELLS] = { 0 }, columns_used = 0, total = 0, gap = 3;
    int total_least = 0, saved_nofill = nofill;

    for (int f = 0; f < table_nformats; f++)
        if (table_formats[f].count > columns_used)
            columns_used = table_formats[f].count;
    for (int r = 0; r < table_nrows; r++)
        for (int c = 0; c < MAX_CELLS; c++)
            if (table_rows[r].cell[c] && c + 1 > columns_used)
                columns_used = c + 1;
    for (int r = 0; r < table_nrows; r++) {
        const struct table_format *f = row_format(&table_rows[r]);

        for (int c = 0; c < columns_used; c++) {
            const char *cell = table_rows[r].cell[c];

            // a cell that runs into those to its right is left to them to make room for
            if (!cell || *cell == CELL_RULE || key_of(f, c) == 's' || key_of(f, c + 1) == 's')
                continue;
            if (columns(cell) > widths[c])
                widths[c] = columns(cell);
            if (longest_word(cell) > least[c])
                least[c] = longest_word(cell);
        }
    }
    for (int c = 0; c < columns_used; c++) {
        total += widths[c];
        total_least += least[c];
    }
    int room = width - margin - gap * (columns_used - 1);

    if (total > room && total_least <= room) {
        int spare = room - total_least, wanted = total - total_least;

        total = 0;
        for (int c = 0; c < columns_used; c++) {
            widths[c] = least[c] + (int)((long)spare * (widths[c] - least[c]) / wanted);
            total += widths[c];
        }
    } else if (total > room) {
        memcpy(widths, least, sizeof widths);
        total = total_least;
        while (total > room) {
            int widest = 0;

            for (int c = 0; c < columns_used; c++)
                if (widths[c] > widths[widest])
                    widest = c;
            if (widths[widest] <= 6)
                break;
            widths[widest]--;
            total--;
        }
    }
    int across = total + gap * (columns_used > 0 ? columns_used - 1 : 0);
    int at = margin + (table_centre && across < width - margin ? (width - margin - across) / 2 : 0);

    nofill = 1;
    if (table_box)
        table_rule(at, across, '-');
    for (int r = 0; r < table_nrows && !failed_output; r++) {
        const struct table_row *row = &table_rows[r];
        const struct table_format *f = row_format(row);
        int lines = 1;

        if (row->rule || (f->count && strchr("_=", f->key[0]) && !row->cell[0])) {
            table_rule(at, across, row->rule == '=' || f->key[0] == '=' ? '=' : '-');
            continue;
        }
        for (int c = 0; c < columns_used; c++) {
            int span = widths[c];

            for (int s = c + 1; s < columns_used && key_of(f, s) == 's'; s++)
                span += gap + widths[s];
            if (row->cell[c] && *row->cell[c] != CELL_RULE && key_of(f, c) != 's') {
                int k = fill_cell(row->cell[c], span, 0, part, text_max);

                if (k > lines)
                    lines = k;
            }
        }
        for (int k = 0; k < lines; k++) {
            line[0] = 0;
            for (int c = 0; c < columns_used; c++) {
                int span = widths[c], pad;
                char key = key_of(f, c);
                const char *cell = row->cell[c];

                if (key == 's')
                    continue;
                for (int s = c + 1; s < columns_used && key_of(f, s) == 's'; s++)
                    span += gap + widths[s];
                if (c)
                    append(line, text_max, "%*s", gap, "");
                if (cell && *cell == CELL_RULE) {
                    part[0] = 0;
                    if (!k)
                        for (int i = 0; i < span && i < (int)text_max - 1; i++)
                            part[i] = cell[1], part[i + 1] = 0;
                } else if (cell) {
                    fill_cell(cell, span, k, part, text_max);
                } else {
                    part[0] = 0;
                }
                pad = span - columns(part);
                if (pad < 0)
                    pad = 0;
                int before = key == 'r' || key == 'n' ? pad : key == 'c' ? pad / 2 : 0;

                append(line, text_max, "%*s%s%c%c%*s", before, "", part, FONT, 'R', pad - before, "");
            }
            // the spaces are to be kept as they are
            for (char *p = line; *p; p++)
                if (*p == ' ')
                    *p = NBSP;
            break_line();
            start_line(at);
            word(line, 'R');
            break_line();
        }
        if (table_box == 2 && r + 1 < table_nrows)
            table_rule(at, across, '-');
    }
    if (table_box)
        table_rule(at, across, '-');
    nofill = saved_nofill;
    table_free_rows();
}

// A line between .TS and .TE.
static void table_line(char *line)
{
    if (table_stage == 4) {
        if (strncmp(line, "T}", 2) == 0) {
            struct table_row *row = &table_rows[table_nrows];

            free(row->cell[table_cell]);
            row->cell[table_cell] = table_block;
            table_block = NULL;
            table_stage = 3;
            if (line[2] == table_tab)
                table_cells(line + 3, table_cell + 1);
            else if (table_nrows < MAX_ROWS - 1)
                table_nrows++;
        } else if (line[0] != '.' && line[0] != '\'') {
            char *d = TEXT(T_TABLE_LINE_D);
            char *more;

            decode(line, d, text_max);
            more = realloc(table_block, strlen(table_block) + strlen(d) + 2);
            if (more) {
                table_block = more;
                if (*table_block)
                    strcat(table_block, " ");
                strcat(table_block, d);
            }
        }
        return;
    }
    if (strncmp(line, ".TE", 3) == 0) {
        table_flush();
        table_end();
        return;
    }
    if (strncmp(line, ".T&", 3) == 0) {
        table_stage = 2;
        table_group = table_nformats;
        table_group_row = table_nrows;
        return;
    }
    if (table_stage == 1) {
        table_stage = 2;
        if (strchr(line, ';')) {
            table_options(line);
            return;
        }
    }
    if (table_stage == 2) {
        table_format_line(line);
        return;
    }
    if (line[0] == '.' || line[0] == '\'')
        return;
    if (table_nrows == MAX_ROWS - 1) {
        // more rows than are kept at once: those so far are written, and the rest after them
        table_flush();
        table_group_row = 0;
    }
    table_new_row();
    if (strcmp(line, "_") == 0 || strcmp(line, "=") == 0) {
        table_rows[table_nrows].rule = line[0] == '=' ? '=' : '-';
        table_nrows++;
        return;
    }
    table_cells(line, 0);
}

// ---- roff's requests, which pages in either language may use

static int skip_depth;              // within the \{ \} of a condition that does not hold
static struct defined *collecting;  // .de: the macro whose lines are being read
static int ignoring;                // .ig
static char end_marker[24];         // what, after a dot, ends a .de or .ig
static char else_stack[MAX_NEST * 4];  // whether each .ie's condition held, for its .el
static int nelse;
static int depth;
static int previous_indent;         // .in with nothing after it goes back to this

static const char *const ignored[] = {
    "ad", "na", "hy", "nh", "ll", "lt", "ta", "ps", "vs", "ss", "cs", "lf", "ns", "rs", "hw", "hc", "pl",
    "po", "pc", "ev", "mso", "cflags", "char", "fam", "fp", "ftr", "tr", "ne", "ec", "eo", "IX", "hlm",
    "hym", "nm", "nn", "ch", "wh", "it", "tm", "ab", "pm", "fl", "kern", "warn", "lg", "uf", "ul", "cu",
    "als", "aln", "rn", "fchar", "schar", "hcode", "hpf", "sty", "mk", "rt", "c2", "cc", "nroff", "troff",
    "cp", "chop", "bd", "di", "da", "LINKSTYLE",
};

static void input_line(char *line);
static void read_lines(FILE *f);

// Runs a line given within another, as the rest of a .if is, on a copy, since lines are changed
// as they are read.
static void run_text(const char *s)
{
    char *copy;

    if (depth >= MAX_DEPTH || !(copy = strdup(s)))
        return;
    depth++;
    input_line(copy);
    depth--;
    free(copy);
}

// The \{ that begin blocks in a line, less the \} that end them.
static int braces(const char *s)
{
    int n = 0;

    for (; *s; s++) {
        if (*s != '\\' || !s[1])
            continue;
        s++;
        n += *s == '{' ? 1 : *s == '}' ? -1 : 0;
    }
    return n;
}

// Takes out the \{ and \} of the blocks of conditions that hold, which have done their work.
static void unbrace(char *line)
{
    char *to = line;

    for (const char *s = line; *s;) {
        if (s[0] == '\\' && (s[1] == '{' || s[1] == '}')) {
            s += 2;
            continue;
        }
        if (s[0] == '\\' && s[1])
            *to++ = *s++;
        *to++ = *s++;
    }
    *to = 0;
}

static void cut_comment(char *line)
{
    for (char *s = line; *s; s++) {
        if (*s != '\\' || !s[1])
            continue;
        if (s[1] == '"' || s[1] == '#') {
            *s = 0;
            return;
        }
        s++;
    }
}

// As roff's copy mode keeps the text of a macro or a string: \\ becomes \, to be read again
// when the text is used.
static void copy_mode(const char *s, char *d)
{
    while (*s) {
        if (s[0] == '\\' && s[1] == '\\') {
            *d++ = '\\';
            s += 2;
        } else {
            *d++ = *s++;
        }
    }
    *d = 0;
}

// The first word of s, which is moved past it and the blanks after it.
static void first_word(const char **sp, char *w, size_t size)
{
    const char *s = *sp;
    size_t k = 0;

    while (*s && *s != ' ' && *s != '\t') {
        if (k < size - 1)
            w[k++] = *s;
        s++;
    }
    w[k] = 0;
    while (*s == ' ' || *s == '\t')
        s++;
    *sp = s;
}

// What follows the condition of a .if, .ie or .el, run if the condition holds: the rest of the
// line, or a block from \{ to \}.
static void conditional(const char *s, int holds)
{
    while (*s == ' ' || *s == '\t')
        s++;
    if (s[0] == '\\' && s[1] == '{') {
        if (!holds) {
            skip_depth = braces(s) > 0 ? braces(s) : 0;
            return;
        }
        for (s += 2; *s == ' ' || *s == '\t'; s++)
            ;
    }
    if (holds && *s)
        run_text(s);
}

// A line of a macro being defined, or one inside .ig, up to the line that ends it.
static void collect(const char *line)
{
    if (line[0] == '.' || line[0] == '\'') {
        const char *s = line + 1 + strspn(line + 1, " \t");
        size_t n = strlen(end_marker);

        if (strncmp(s, end_marker, n) == 0 && (!s[n] || s[n] == ' ' || s[n] == '\t')) {
            collecting = NULL;
            ignoring = 0;
            return;
        }
    }
    if (ignoring || !collecting)
        return;
    char *copy = malloc(strlen(line) + 2);

    if (!copy)
        return;
    copy_mode(line, copy);
    strcat(copy, "\n");
    define(user_macros, &nuser_macros, collecting->name, copy, 1);
    free(copy);
}

// Puts a macro's arguments in place of \$1 to \$9, \$* and \$@ in a line of it.
static void substitute(const char *s, char *const *argv, int argc, char *d, size_t size)
{
    size_t n = 0;

#define ADD(c)                     \
    do {                           \
        char added_ = (char)(c);   \
                                   \
        if (n < size - 1)          \
            d[n++] = added_;       \
    } while (0)
    while (*s) {
        if (s[0] != '\\' || s[1] != '$') {
            if (s[0] == '\\' && s[1])
                ADD(*s++);
            ADD(*s++);
            continue;
        }
        s += 2;
        if (*s == '*' || *s == '@') {
            int quoted = *s++ == '@';

            for (int i = 0; i < argc; i++) {
                if (i)
                    ADD(' ');
                if (quoted)
                    ADD('"');
                for (const char *t = argv[i]; *t; t++)
                    ADD(*t);
                if (quoted)
                    ADD('"');
            }
            continue;
        }
        int i = -1;

        if (isdigit((unsigned char)*s)) {
            i = *s++ - '0';
        } else if (*s == '(' && isdigit((unsigned char)s[1]) && isdigit((unsigned char)s[2])) {
            i = (s[1] - '0') * 10 + s[2] - '0';
            s += 3;
        }
        if (i >= 1 && i <= argc)
            for (const char *t = argv[i - 1]; *t; t++)
                ADD(*t);
    }
#undef ADD
    d[n] = 0;
}

// Runs a macro the page defined, with its arguments in place of \$1 and the like.
static void expand(const struct defined *m, const char *rest)
{
    struct arg *a = malloc(MAX_ARGS * sizeof *a);
    char **argv = malloc(MAX_ARGS * sizeof *argv);
    char *text = strdup(m->text ? m->text : ""), *line = malloc(text_max), *args = NULL;
    int n = 0;

    if (a && argv && text && line && depth < MAX_DEPTH) {
        size_t total = 1;

        n = split_args(rest, a, 0);
        for (int i = 0; i < n; i++)
            total += strlen(a[i].raw) + 1;
        // copied, since the macro's own lines are split into the same buffers as these
        args = malloc(total);
    }
    if (args) {
        char *at = args;
        int saved_argc = macro_argc;

        for (int i = 0; i < n; i++) {
            argv[i] = strcpy(at, a[i].raw);
            at += strlen(at) + 1;
        }
        macro_argc = n;
        depth++;
        for (char *l = text; *l;) {
            char *end = strchr(l, '\n');

            if (end)
                *end = 0;
            substitute(l, argv, n, line, text_max);
            input_line(line);
            if (!end)
                break;
            l = end + 1;
        }
        depth--;
        macro_argc = saved_argc;
    }
    free(a);
    free(argv);
    free(text);
    free(line);
    free(args);
}

// .so: the lines of another file, as in ".so man1/other.1", which is looked for from the
// directory above the page's, then from the page's own.
static void include(const char *name)
{
    char path[600];
    FILE *f = NULL;
    const char *slash = strrchr(page_file, '/');

    if (name[0] != '/' && slash) {
        const char *up = slash;

        while (up > page_file && up[-1] != '/')
            up--;
        snprintf(path, sizeof path, "%.*s%s", (int)(up - page_file), page_file, name);
        f = fopen(path, "r");
        if (!f) {
            snprintf(path, sizeof path, "%.*s/%s", (int)(slash - page_file), page_file, name);
            f = fopen(path, "r");
        }
    } else if (name[0] != '/') {
        snprintf(path, sizeof path, "../%s", name);
        f = fopen(path, "r");
    }
    if (!f)
        f = fopen(name, "r");
    if (!f) {
        warn_page("no file to include: ", name);
        return;
    }
    if (depth < MAX_DEPTH) {
        depth++;
        read_lines(f);
        depth--;
    }
    fclose(f);
}

// Carries out one of roff's requests; 0 if name is not one.
static int request(const char *name, const char *rest)
{
    const char *s = rest + strspn(rest, " \t");
    char key[24];

    // groff's .de1 and the like differ from .de only in roff's compatibility mode
    if (strcmp(name, "de1") == 0 || strcmp(name, "dei") == 0 || strcmp(name, "am1") == 0 || strcmp(name, "ds1") == 0 ||
        strcmp(name, "as1") == 0) {
        char base[3] = { name[0], name[1], 0 };

        return request(base, rest);
    }

    if (strcmp(name, "br") == 0 || strcmp(name, "bp") == 0) {
        break_line();
    } else if (strcmp(name, "sp") == 0) {
        long u = *s ? expression(&s, 'v') : 40;
        int lines = (int)((u + 20) / 40);

        break_line();
        if (lines > 0)
            want_blank = 1;
        for (int i = 1; i < lines && written; i++) {
            emit("\n");
            written++;
        }
    } else if (strcmp(name, "nf") == 0 || strcmp(name, "fi") == 0) {
        break_line();
        nofill = name[0] == 'n';
    } else if (strcmp(name, "ft") == 0) {
        first_word(&s, key, sizeof key);
        int font = !*key || strcmp(key, "P") == 0 ? previous_font : font_of(key);

        previous_font = text_font;
        text_font = font;
    } else if (strcmp(name, "in") == 0 || strcmp(name, "ti") == 0) {
        int relative = *s == '+' || *s == '-';
        int at = (relative ? margin : 0) + distance(s, 0);

        at = at < 0 ? 0 : at > width / 2 ? width / 2 : at;
        break_line();
        if (name[0] == 't') {
            start_line(at);
        } else if (!*s) {
            int was = margin;

            margin = previous_indent;
            previous_indent = was;
        } else {
            previous_indent = margin;
            margin = at;
        }
    } else if (strcmp(name, "ce") == 0) {
        centre_lines = *s ? atoi(s) : 1;
    } else if (strcmp(name, "ds") == 0 || strcmp(name, "as") == 0) {
        first_word(&s, key, sizeof key);
        // a quote at the start lets the text begin with blanks
        if (*s == '"')
            s++;
        char *text = malloc(strlen(s) + 1);

        if (text && *key) {
            copy_mode(s, text);
            define(strings, &nstrings, key, text, name[0] == 'a');
        }
        free(text);
    } else if (strcmp(name, "de") == 0 || strcmp(name, "am") == 0 || strcmp(name, "ig") == 0) {
        first_word(&s, key, sizeof key);
        if (name[0] == 'i') {
            ignoring = 1;
            snprintf(end_marker, sizeof end_marker, "%s", *key ? key : ".");
        } else {
            collecting = *key ? define(user_macros, &nuser_macros, key, "", name[0] == 'a') : NULL;
            ignoring = !collecting;
            first_word(&s, key, sizeof key);
            snprintf(end_marker, sizeof end_marker, "%s", *key ? key : ".");
        }
    } else if (strcmp(name, "rm") == 0) {
        first_word(&s, key, sizeof key);
        undefine(strings, &nstrings, key);
        undefine(user_macros, &nuser_macros, key);
    } else if (strcmp(name, "nr") == 0) {
        first_word(&s, key, sizeof key);
        if (*key && *s) {
            int relative = *s == '+' || *s == '-';
            long v = expression(&s, 'u');

            set_register(key, relative ? register_value(key) + v : v);
        }
    } else if (strcmp(name, "rr") == 0) {
        first_word(&s, key, sizeof key);
        struct number *r = find_register(key);

        if (r)
            *r = registers[--nregisters];
    } else if (strcmp(name, "if") == 0 || strcmp(name, "ie") == 0) {
        int holds = condition(&s);

        if (name[1] == 'e' && nelse < (int)sizeof else_stack)
            else_stack[nelse++] = (char)holds;
        conditional(s, holds);
    } else if (strcmp(name, "el") == 0) {
        conditional(s, nelse ? !else_stack[--nelse] : 0);
    } else if (strcmp(name, "so") == 0) {
        include(s);
    } else if (strcmp(name, "TS") == 0) {
        table_begin();
    } else if (strcmp(name, "TE") == 0 || strcmp(name, "T&") == 0) {
        // outside a table, as a page may have them when it was meant for tbl to read first
        return 1;
    } else if (strcmp(name, "nop") == 0) {
        run_text(s);
    } else if (strcmp(name, "do") == 0) {
        char *line = malloc(strlen(s) + 2);

        if (line) {
            line[0] = '.';
            strcpy(line + 1, s);
            run_text(line);
            free(line);
        }
    } else {
        for (size_t i = 0; i < sizeof ignored / sizeof ignored[0]; i++)
            if (strcmp(ignored[i], name) == 0)
                return 1;
        return 0;
    }
    return 1;
}

// A line that begins with a request or a macro of either language.
static void control_line(const char *name, const char *rest)
{
    struct defined *m;

    if (request(name, rest))
        return;
    m = find_defined(user_macros, nuser_macros, name);
    if (m) {
        expand(m, rest);
        return;
    }
    if (!man_pages && !mdoc_pages) {
        if (is_man_macro(name))
            man_pages = 1;
        else if (find_macro(name))
            mdoc_pages = 1;
    }
    if (man_pages)
        man_macro_line(name, rest);
    else
        macro_line(name, rest);
}

// The line after .SH or .SS with nothing after them, which is the heading.
static void man_heading_text(const char *line)
{
    struct arg a[MAX_ARGS];
    int n = split_args(line, a, 0);

    heading_line(a, n, next_heading == 'H' ? 0 : SUBHEAD, next_heading == 'H');
    next_heading = 0;
}

// One line of the page, or of a macro or a file within it.
static void input_line(char *line)
{
    int joined = continue_line;

    if (collecting || ignoring) {
        collect(line);
        return;
    }
    if (skip_depth) {
        skip_depth += braces(line);
        if (skip_depth < 0)
            skip_depth = 0;
        return;
    }
    cut_comment(line);
    if (table_stage) {
        table_line(line);
        return;
    }
    continue_line = 0;
    if (line[0] == '.' || line[0] == '\'') {
        char *s = line + 1, name[24];
        size_t len = 0;

        while (*s == ' ' || *s == '\t')
            s++;
        while (*s && *s != ' ' && *s != '\t' && *s != '\\' && len < sizeof name - 1)
            name[len++] = *s++;
        name[len] = 0;
        if (!len)
            return;
        // the \{ of a condition's block is for conditional() to see
        if (strcmp(name, "if") != 0 && strcmp(name, "ie") != 0 && strcmp(name, "el") != 0)
            unbrace(s);
        for (size_t end = strlen(s); end && (s[end - 1] == ' ' || s[end - 1] == '\t');)
            s[--end] = 0;
        if (joined)
            attach = 1;
        control_line(name, s);
    } else {
        unbrace(line);
        if (joined && *line)
            attach = 1;
        from_text = 1;
        if (next_heading)
            man_heading_text(line);
        else
            text_line(line);
        from_text = 0;
    }
    if (!continue_line)
        end_of_input_line();
    if (!depth && man_tag && words && !next_font)
        man_finish_tag();
}

// Where to divide a line of text that is too long to read whole: at a space that is not part
// of an escape and does not follow what may be the end of a sentence. 0 if there is none.
static size_t dividing_space(const char *line, size_t n)
{
    while (--n > text_max / 2)
        if (line[n] == ' ' && line[n - 1] != ' ' && !strchr("\\.!?\")]'", line[n - 1]))
            return n;
    return 0;
}

// Reads the lines of a page, or of a file it includes; a line that ends in a backslash goes on
// in the next.
static void read_lines(FILE *f)
{
    char *line = malloc(text_max);
    size_t len = 0;

    if (!line)
        return;
    while (!failed_output && fgets(line + len, (int)(text_max - len), f)) {
        size_t n = len + strlen(line + len), slashes = 0, at;

        if (n == text_max - 1 && line[n - 1] != '\n' && (at = dividing_space(line, n))) {
            line[at++] = 0;
            input_line(line);
            // the rest is text, whatever it begins with
            memmove(line + 2, line + at, n - at + 1);
            memcpy(line, "\\&", 2);
            len = n - at + 2;
            continue;
        }
        if (!depth)
            page_line++;
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = 0;
        while (slashes < n && line[n - 1 - slashes] == '\\')
            slashes++;
        if (slashes % 2 && n < text_max - 2) {
            len = n - 1;
            line[len] = 0;
            continue;
        }
        len = 0;
        input_line(line);
    }
    if (len)
        input_line(line);
    free(line);
}

static void reset(void)
{
    title[0] = section[0] = date[0] = os[0] = page_name[0] = heading[0] = 0;
    header_done = synopsis_names = 0;
    out_len = 0;
    col = words = 0;
    line_font = 'R';
    margin = 0;
    attach = sentence = 0;
    spacing = 1;
    after_unspaced = from_text = 0;
    want_blank = written = after_heading = 0;
    nofill = keep = 0;
    nlists = nblocks = 0;
    tag_open = 0;
    function_args = -1;
    in_reference = 0;
    continue_line = 0;
    text_font = previous_font = 'R';
    last_word[0] = 0;
    volume_text[0] = 0;
    man_pages = mdoc_pages = 0;
    man_reset();
    next_heading = compact = 0;
    link_target[0] = 0;
    forget_definitions();
    macro_argc = 0;
    skip_depth = ignoring = nelse = depth = 0;
    collecting = NULL;
    previous_indent = centre_lines = 0;
    table_end();
}

static int format(const char *path)
{
    FILE *f = fopen(path, "r");

    if (!f) {
        fprintf(stderr, "man: %s: %s\n", path, strerror(errno));
        return 1;
    }
    reset();
    page_file = path;
    page_line = 0;
    read_lines(f);
    fclose(f);
    if (table_stage) {
        table_flush();
        table_end();
    }
    footer();
    forget_definitions();
    fflush(stdout);
    return 0;
}

static void make_texts(void)
{
    for (text_max = TEXT_MOST; text_max >= TEXT_LEAST; text_max /= 2) {
        void *all = malloc(TEXTS * text_max + TEXT_SPARE);

        free(all);
        if (all && (texts = calloc(TEXTS, text_max)))
            break;
    }
    if (!texts) {
        fprintf(stderr, "man: out of memory\n");
        exit(1);
    }
    out = TEXT(T_OUT);
    reference = TEXT(T_REFERENCE);
    raw_buffer = TEXT(T_RAW_BUFFER);
    text_buffer = TEXT(T_TEXT_BUFFER);
}

// ---- finding pages

// The names and the one-line description in a page's NAME section: from .Nm and .Nd in mdoc,
// and in man(7) from the text, "name, name \- what it is".
static int summary(const char *path, char *names, size_t names_size, char *description, size_t description_size)
{
    FILE *f = fopen(path, "r");
    char *line = TEXT(T_SUMMARY_LINE);
    char *text = TEXT(T_SUMMARY_TEXT);
    char *part = TEXT(T_SUMMARY_PART);
    int in_name = 0, saved_font = text_font;

    names[0] = description[0] = text[0] = 0;
    if (!f)
        return 0;
    text_font = 'R';
    while (fgets(line, text_max, f)) {
        struct arg a[MAX_ARGS];
        int n;

        line[strcspn(line, "\r\n")] = 0;
        if (strncmp(line, ".Sh", 3) == 0 || strncmp(line, ".SH", 3) == 0) {
            if (in_name)
                break;
            in_name = strstr(line, "NAME") != NULL;
            continue;
        }
        if (!in_name)
            continue;
        if (strncmp(line, ".Nm", 3) == 0) {
            n = split_args(line + 3, a, 0);
            for (int i = 0; i < n; i++) {
                if (delimiter(&a[i]))
                    continue;
                plain(a[i].raw, part, text_max);
                append(names, names_size, "%s%s", names[0] ? ", " : "", part);
            }
        } else if (strncmp(line, ".Nd", 3) == 0) {
            n = split_args(line + 3, a, 0);
            words_of(a, n, description, description_size);
            strip_marks(description);
        } else if (line[0] != '.' && line[0] != '\'') {
            append(text, text_max, "%s%s", text[0] ? " " : "", line);
        } else {
            // man(7)'s fonts, as in ".B name"
            const char *macro = line + 1 + strspn(line + 1, " \t");
            size_t len = strcspn(macro, " \t");

            if (len && len <= 2 && strspn(macro, "BIR") == len) {
                n = split_args(macro + len, a, 0);
                for (int i = 0; i < n; i++)
                    append(text, text_max, "%s%s", (i == 0 && text[0]) || (i && len == 1) ? " " : "", a[i].raw);
            }
        }
    }
    fclose(f);
    if (!names[0] && text[0]) {
        char *dash = strstr(text, " \\-"), *after = dash ? dash + 3 : NULL;

        if (!dash && (dash = strstr(text, "\\-")))
            after = dash + 2;
        if (!dash && (dash = strstr(text, " - ")))
            after = dash + 3;
        if (dash) {
            *dash = 0;
            plain(text, names, names_size);
            plain(after, description, description_size);
        }
    }
    text_font = saved_font;
    return names[0] != 0;
}

static int has_name(const char *names, const char *name)
{
    size_t n = strlen(name);

    for (const char *s = names; *s;) {
        size_t len = strcspn(s, ",");

        if (len == n && strncmp(s, name, n) == 0)
            return 1;
        s += len;
        while (*s == ',' || *s == ' ')
            s++;
    }
    return 0;
}

static const char *manpath(void)
{
    const char *p = getenv("MANPATH");

    return p && *p ? p : "/usr/share/man";
}

// Calls fn for each page under MANPATH in the section given, or in all of them, until it
// returns nonzero. The file's name is in path, and its section after the last dot.
static int each_page(const char *only, int (*fn)(const char *path, const char *section, void *arg), void *arg)
{
    const char *dirs = manpath();

    while (*dirs) {
        size_t len = strcspn(dirs, ":");
        char dir[256];

        snprintf(dir, sizeof dir, "%.*s", (int)len, dirs);
        dirs += len + (dirs[len] == ':');
        for (size_t s = 0; s < sizeof sections / sizeof sections[0]; s++) {
            const char *sec = sections[s];
            char subdir[300];

            if (only && strcmp(only, sec) != 0)
                continue;
            snprintf(subdir, sizeof subdir, "%s/man%s", dir, sec);
            DIR *d = opendir(subdir);
            struct dirent *e;

            if (!d)
                continue;
            while ((e = readdir(d))) {
                char path[600];

                if (e->d_name[0] == '.')
                    continue;
                snprintf(path, sizeof path, "%s/%s", subdir, e->d_name);
                if (fn(path, sec, arg)) {
                    closedir(d);
                    return 1;
                }
            }
            closedir(d);
        }
    }
    return 0;
}

struct search {
    const char *name;
    char path[600];
};

static int named_in_page(const char *path, const char *sec, void *arg)
{
    struct search *s = arg;
    char names[512], description[512];

    (void)sec;
    if (!summary(path, names, sizeof names, description, sizeof description) || !has_name(names, s->name))
        return 0;
    snprintf(s->path, sizeof s->path, "%s", path);
    return 1;
}

// The file of the page for a name, from a section or the first section that has one.
static int find_page(const char *name, const char *only, char *path, size_t size)
{
    const char *dirs = manpath();
    struct stat st;

    while (*dirs) {
        size_t len = strcspn(dirs, ":");

        for (size_t s = 0; s < sizeof sections / sizeof sections[0]; s++) {
            const char *sec = only ? only : sections[s];

            snprintf(path, size, "%.*s/man%s/%s.%s", (int)len, dirs, sec, name, sec);
            if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
                return 1;
            if (only)
                break;
        }
        dirs += len + (dirs[len] == ':');
    }
    struct search search = { name, "" };

    if (each_page(only, named_in_page, &search)) {
        snprintf(path, size, "%s", search.path);
        return 1;
    }
    return 0;
}

// ---- man -k

struct found {
    char **lines;
    size_t count, room;
    char **words;
    int nwords;
};

static int contains(const char *text, const char *w)
{
    size_t n = strlen(w);

    for (; *text; text++)
        if (strncasecmp(text, w, n) == 0)
            return 1;
    return 0;
}

static int match_page(const char *path, const char *sec, void *arg)
{
    struct found *f = arg;
    char names[512], description[512], line[1100];

    if (!summary(path, names, sizeof names, description, sizeof description))
        return 0;
    for (int i = 0; i < f->nwords; i++) {
        if (contains(names, f->words[i]) || contains(description, f->words[i])) {
            snprintf(line, sizeof line, "%s(%s) - %s", names, sec, description);
            if (f->count == f->room) {
                f->room = f->room ? f->room * 2 : 32;
                f->lines = realloc(f->lines, f->room * sizeof *f->lines);
                if (!f->lines) {
                    fprintf(stderr, "man: out of memory\n");
                    exit(1);
                }
            }
            f->lines[f->count++] = strdup(line);
            break;
        }
    }
    return 0;
}

static int by_text(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static int apropos(char **words, int nwords)
{
    struct found f = { NULL, 0, 0, words, nwords };

    each_page(NULL, match_page, &f);
    if (!f.count) {
        fprintf(stderr, "man: nothing found\n");
        return 1;
    }
    qsort(f.lines, f.count, sizeof *f.lines, by_text);
    for (size_t i = 0; i < f.count; i++) {
        if (f.lines[i])
            puts(f.lines[i]);
        free(f.lines[i]);
    }
    free(f.lines);
    return 0;
}

// ---- the pager

// Has what is written to stdout go to a file with no name, for the pager to read. Returns what
// stdout was, or -1 if there is nowhere for the file, when the page goes to the terminal as it is.
static int start_paging(void)
{
    const char *dir = getenv("TMPDIR");
    char path[256];
    int fd, terminal;

    if (!dir || !*dir)
        dir = "/tmp";
    snprintf(path, sizeof path, "%s/man.XXXXXX", dir);
    fd = mkstemp(path);
    if (fd < 0) {
        fprintf(stderr, "man: %s: %s\n", dir, strerror(errno));
        return -1;
    }
    unlink(path);
    fflush(stdout);
    terminal = dup(1);
    if (terminal >= 0)
        dup2(fd, 1);
    close(fd);
    return terminal;
}

// Shows the file through the pager, which takes the place of this program: there need not be
// memory for both for as long as the page is read. Returns only if it cannot be started.
static int show_pages(int terminal, int status)
{
    const char *pager = getenv("MANPAGER");
    char buffer[512];
    ssize_t n;

    dup2(1, 0);
    dup2(terminal, 1);
    close(terminal);
    lseek(0, 0, SEEK_SET);
    if (!pager || !*pager)
        pager = getenv("PAGER");
    if ((!pager || !*pager) && !status) {
        execlp("more", "more", (char *)NULL);
    } else {
        // the exit status is to say that a page was not found, when it was not
        snprintf(buffer, sizeof buffer, "%s\n%s", pager && *pager ? pager : "more", status ? "exit 1" : "");
        execlp("sh", "sh", "-c", buffer, (char *)NULL);
    }
    fprintf(stderr, "man: the pager could not be started: %s\n", strerror(errno));
    while ((n = read(0, buffer, sizeof buffer)) > 0)
        fwrite(buffer, 1, (size_t)n, stdout);
    fflush(stdout);
    return 1;
}

static int is_section(const char *s)
{
    return isdigit((unsigned char)s[0]) && strlen(s) <= 3;
}

static void usage(void)
{
    fprintf(stderr, "usage: man [-W] [SECTION] NAME...\n"
                    "       man -k WORD...\n"
                    "       man -w [SECTION] NAME...\n"
                    "       man [-W] -l FILE...\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int keyword = 0, where = 0, files = 0, status = 0, c;
    const char *only = NULL;

    while ((c = getopt(argc, argv, "klwW")) != -1) {
        switch (c) {
        case 'k':
            keyword = 1;
            break;
        case 'l':
            files = 1;
            break;
        case 'w':
            where = 1;
            break;
        case 'W':
            warn_unknown = 1;
            break;
        default:
            usage();
        }
    }
    argv += optind;
    argc -= optind;
    if (!argc)
        usage();
    make_texts();
    if (keyword)
        return apropos(argv, argc);
    if (!files && argc > 1 && is_section(argv[0])) {
        only = argv[0];
        argv++;
        argc--;
    }

    char **paths = calloc((size_t)argc, sizeof *paths);
    int found = 0;

    if (!paths)
        return 1;
    for (int i = 0; i < argc; i++) {
        char path[600];

        if (files || strchr(argv[i], '/')) {
            paths[i] = argv[i];
        } else if (find_page(argv[i], only, path, sizeof path)) {
            paths[i] = strdup(path);
        } else {
            if (only)
                fprintf(stderr, "man: no page for %s in section %s\n", argv[i], only);
            else
                fprintf(stderr, "man: no page for %s\n", argv[i]);
            status = 1;
            continue;
        }
        found++;
        if (where)
            puts(paths[i]);
    }
    if (where || !found) {
        for (int i = 0; i < argc; i++)
            if (paths[i] != argv[i])
                free(paths[i]);
        free(paths);
        return status;
    }

    int cols = 0;
    struct winsize ws;
    const char *term = getenv("TERM");
    int terminal = -1;

    if (isatty(1)) {
        if (ioctl(1, TIOCGWINSZ, &ws) == 0)
            cols = ws.ws_col;
        fancy = !term || strcmp(term, "dumb") != 0;
        terminal = start_paging();
    }
    if (!cols && getenv("COLUMNS"))
        cols = atoi(getenv("COLUMNS"));
    // a column to spare at the right, and no wider than suits reading
    width = cols ? cols - 1 : 78;
    if (width > 78)
        width = 78;
    if (width < 20)
        width = 20;

    for (int i = 0; i < argc && !failed_output; i++)
        if (paths[i])
            status |= format(paths[i]);
    if (fflush(stdout) == EOF || failed_output) {
        fprintf(stderr, "man: not all of it could be written: %s\n", strerror(errno));
        status = 1;
    }
    if (terminal >= 0)
        status = show_pages(terminal, status);
    for (int i = 0; i < argc; i++)
        if (paths[i] != argv[i])
            free(paths[i]);
    free(paths);
    return status;
}
