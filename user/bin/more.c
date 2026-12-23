// more: shows text a screenful at a time.
//
//   more [FILE...]
//
// Shows the files given, or what it is sent, as much as fits on the terminal at a time, and
// waits for a key:
//
//   Space, f, PgDn, Ctrl-F   the next screenful       b, PgUp, Ctrl-B   the one before
//   Enter, j, Down           the next line            k, Up             the line before
//   d                        half a screenful on      u                 half a screenful back
//   g, Home, <               the start                G, End, >         the end
//   /TEXT Enter              the next line with TEXT in it, a regular expression that ignores
//                            case unless it has capitals; n finds the next, N the one before
//   Ctrl-L                   draws the screen again   q                 quits, as Space does at the end
//
// Text that fits on the screen is written without waiting, and anything not written to a
// terminal is copied as cat would. Lines wider than the terminal go on to the next row. The
// escape sequences that make text bold or underlined, which man writes, are kept; others are
// left out, since they would move the cursor about the screen.
//
// Only where lines begin is kept in memory. The text is read from the file each time it is
// shown, or if it comes from a pipe or from several files, from a copy made in TMPDIR, or /tmp,
// as it is read.

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define KEY_CTRL(c) ((c) & 0x1f)
#define SEQUENCE_MS 50

enum {
    K_UP = 0x100,
    K_DOWN,
    K_PAGE_UP,
    K_PAGE_DOWN,
    K_HOME,
    K_END,
    K_RESIZED,
};

// The text: a file that was given, or the copy.
static int store = -1;
static int copying;
static off_t store_size;  // of the copy so far
static int store_full;

// Where every index_step-th line begins, as many as have been found. When there is no room
// left, every other one is dropped and the step doubled, so a text can be of any length.
#define INDEX_ROOM 512
static off_t line_index[INDEX_ROOM];
static size_t index_step = 1;
static size_t nlines;
static off_t next_line;  // where the line after those begins
static int all_read;

static char **files;
static int nfiles, next_file;
static int in = -1;

static int rows = 24, cols = 80;
static int tty = -1;
static struct termios saved_modes;
static int raw;
static volatile sig_atomic_t resized, continued;

static char out_buffer[2048];
static size_t out_len;

static void flush_out(void)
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

static void out(const char *s, size_t n)
{
    while (n) {
        size_t room_left = sizeof out_buffer - out_len, take = n < room_left ? n : room_left;

        memcpy(out_buffer + out_len, s, take);
        out_len += take;
        s += take;
        n -= take;
        if (out_len == sizeof out_buffer)
            flush_out();
    }
}

static void outs(const char *s)
{
    out(s, strlen(s));
}

// ---- the text

#define BLOCK 1024

struct block {
    off_t at;
    ssize_t len;
    unsigned used;
    char data[BLOCK];
};

// Returns the block that has the byte at an offset, or NULL past the end. There are two, for
// a line that goes on from one to the next.
static const struct block *block_at(off_t at)
{
    static struct block blocks[2];
    static unsigned uses;
    off_t start = at - at % BLOCK;
    struct block *b = NULL;

    for (int i = 0; i < 2; i++)
        if (blocks[i].len > 0 && blocks[i].at == start)
            b = &blocks[i];
    // a copy may have grown since the block was read
    if (!b || at - start >= b->len) {
        if (!b)
            b = blocks[0].used <= blocks[1].used ? &blocks[0] : &blocks[1];
        b->at = start;
        do
            b->len = pread(store, b->data, BLOCK, start);
        while (b->len < 0 && errno == EINTR);
    }
    b->used = ++uses;
    return b->len > at - start ? b : NULL;
}

// The character at an offset, or -1 at the end of a line or of the text.
static int char_at(off_t at)
{
    const struct block *b = block_at(at);
    unsigned char c = b ? (unsigned char)b->data[at - b->at] : '\n';

    return c == '\n' ? -1 : c;
}

// Finds the end of the line that has the byte at an offset. Returns whether there is a newline
// there, rather than the end of the text.
static int line_end(off_t *at)
{
    const struct block *b;

    while ((b = block_at(*at))) {
        const char *from = b->data + (*at - b->at);
        size_t n = (size_t)(b->len - (*at - b->at));
        const char *end = memchr(from, '\n', n);

        *at += end ? end - from : (off_t)n;
        if (end)
            return 1;
    }
    return 0;
}

static void store_put(const char *s, size_t n)
{
    while (n && !store_full) {
        ssize_t put = pwrite(store, s, n, store_size);

        if (put < 0 && errno == EINTR)
            continue;
        if (put <= 0) {
            store_full = 1;
            break;
        }
        store_size += put;
        s += put;
        n -= (size_t)put;
    }
}

// Ends the last line of the copy, so that what comes next begins one.
static void store_end_line(void)
{
    if (store_size && char_at(store_size - 1) >= 0)
        store_put("\n", 1);
}

static void store_line(const char *s)
{
    store_end_line();
    store_put(s, strlen(s));
    store_put("\n", 1);
}

// Says what is wrong with the file being read, in the text if there is one, where it will be
// seen without spoiling the screen.
static void complain(void)
{
    char message[300];

    snprintf(message, sizeof message, "more: %s: %s", files[next_file - 1], strerror(errno));
    if (copying)
        store_line(message);
    else
        fprintf(stderr, "%s\n", message);
}

static int open_next(void)
{
    while (next_file < nfiles) {
        const char *name = files[next_file++];

        in = strcmp(name, "-") == 0 ? 0 : open(name, O_RDONLY);
        if (in < 0) {
            complain();
            continue;
        }
        if (nfiles > 1 && copying) {
            store_line("::::::::::::::");
            store_line(name);
            store_line("::::::::::::::");
        }
        return 1;
    }
    return 0;
}

// Reads on in the files given. Returns the bytes read, or 0 when there are no more.
static size_t read_input(char *buffer, size_t size)
{
    while (in >= 0 || open_next()) {
        ssize_t n = read(in, buffer, size);

        if (n > 0)
            return (size_t)n;
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            complain();
        if (in != 0)
            close(in);
        in = -1;
        if (copying)
            store_end_line();
    }
    return 0;
}

// Settles where the text is to be read from. Returns -1 if there is nowhere to keep a copy.
static int open_store(void)
{
    struct stat st;

    if (nfiles == 1) {
        int fd = strcmp(files[0], "-") == 0 ? 0 : open(files[0], O_RDONLY);

        // what /proc has is made as it is read, and says that its size is 0
        if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            off_t at = lseek(fd, 0, SEEK_CUR);

            store = fd;
            next_line = at > 0 ? at : 0;
            return 0;
        }
        // opening it again would break off a pipe with a name, and lose what a device had sent
        if (fd >= 0) {
            in = fd;
            next_file = 1;
        }
    }

    const char *dir = getenv("TMPDIR");
    char path[256];

    if (!dir || !*dir)
        dir = "/tmp";
    snprintf(path, sizeof path, "%s/more.XXXXXX", dir);
    store = mkstemp(path);
    if (store < 0) {
        fprintf(stderr, "more: %s: %s\n", dir, strerror(errno));
        return -1;
    }
    // it has no name from here on, so it goes when more does, however that ends
    unlink(path);
    copying = 1;
    return 0;
}

static void add_line(off_t at)
{
    if (nlines == INDEX_ROOM * index_step) {
        for (size_t i = 0; i < INDEX_ROOM / 2; i++)
            line_index[i] = line_index[i * 2];
        index_step *= 2;
    }
    if (nlines % index_step == 0)
        line_index[nlines / index_step] = at;
    nlines++;
}

// Finds another line. Returns 0 once everything has been read.
static int read_line(void)
{
    off_t end = next_line;

    while (!all_read) {
        int whole = line_end(&end);

        if (!whole && copying && !store_full) {
            char buffer[512];
            size_t n = read_input(buffer, sizeof buffer);

            if (n) {
                store_put(buffer, n);
                continue;
            }
            // a file that could not be read has left a line, which is still to be found
            copying = 0;
            continue;
        }
        if (!whole) {
            all_read = 1;
            if (end == next_line)
                break;
        }
        add_line(next_line);
        next_line = end + whole;
        return 1;
    }
    return 0;
}

// Whether line i is there, reading up to it if need be.
static int have(size_t i)
{
    while (i >= nlines && read_line())
        ;
    return i < nlines;
}

// Where line i, one that is there, begins.
static off_t line_at(size_t i)
{
    static size_t last;
    static off_t last_at = -1;
    size_t from = i - i % index_step;
    off_t at = line_index[i / index_step];

    // the line asked for is most often the one after the last one asked for
    if (last_at >= 0 && last <= i && last > from) {
        from = last;
        at = last_at;
    }
    for (; from < i; from++) {
        line_end(&at);
        at++;
    }
    last = i;
    last_at = at;
    return at;
}

// ---- showing lines

// The length of the escape sequence at an offset, and whether it changes the look of the text.
static int escape_length(off_t at, int *sgr)
{
    int n = 2, c = char_at(at + 1);

    *sgr = 0;
    if (c != '[')
        return c >= 0 ? 2 : 1;
    while ((c = char_at(at + n)) >= 0 && (isdigit(c) || c == ';' || c == '?'))
        n++;
    if (c < 0)
        return n;
    *sgr = c == 'm';
    return n + 1;
}

static void out_text(off_t at, int n)
{
    for (int i = 0; i < n; i++) {
        char c = (char)char_at(at + i);

        out(&c, 1);
    }
}

// Writes as much of the line at an offset as fits in max_rows rows, or only counts the rows if
// draw is 0. Returns the rows it takes.
static int show(off_t at, int max_rows, int draw)
{
    int col = 0, row = 1, styled = 0, c;

    while ((c = char_at(at)) >= 0) {
        char shown[8];
        int len = 1, width = 1;

        if (c == '\033') {
            int sgr;

            len = escape_length(at, &sgr);
            if (sgr && draw) {
                out_text(at, len);
                styled = 1;
            }
            at += len;
            continue;
        }
        if (c == '\t') {
            width = 8 - col % 8;
            memset(shown, ' ', (size_t)width);
        } else if (c < ' ' || c == 0x7f) {
            shown[0] = '^';
            shown[1] = c == 0x7f ? '?' : (char)(c + '@');
            width = 2;
        } else if (c >= 0x80) {
            // a character in UTF-8 is written whole
            for (int next; len < 4 && (next = char_at(at + len)) >= 0 && (next & 0xc0) == 0x80;)
                len++;
        }
        if (col + width > cols && col > 0) {
            if (row == max_rows)
                break;
            if (draw)
                outs("\r\n");
            row++;
            col = 0;
            if (c == '\t') {
                width = 8;
                memset(shown, ' ', sizeof shown);
            }
        }
        if (draw) {
            if (c < ' ' || c == 0x7f)
                out(shown, (size_t)width);
            else
                out_text(at, len);
        }
        col += width;
        at += len;
    }
    if (styled && draw)
        outs("\033[0m");
    return row;
}

static int rows_of(size_t i)
{
    return show(line_at(i), 1 << 30, 0);
}

// ---- the terminal

static void cooked(void)
{
    if (raw) {
        tcsetattr(tty, TCSANOW, &saved_modes);
        raw = 0;
    }
}

static void uncooked(void)
{
    struct termios t = saved_modes;

    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(tty, TCSANOW, &t) == 0)
        raw = 1;
}

static void measure(void)
{
    struct winsize ws;
    const char *e;

    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row && ws.ws_col) {
        rows = ws.ws_row;
        cols = ws.ws_col;
        return;
    }
    if ((e = getenv("LINES")) && atoi(e) > 2)
        rows = atoi(e);
    if ((e = getenv("COLUMNS")) && atoi(e) > 8)
        cols = atoi(e);
}

// From a signal handler, where the buffered output cannot be used.
static void clear_prompt(void)
{
    ssize_t n = write(1, "\r\033[K", 4);

    (void)n;
}

static void on_end(int sig)
{
    cooked();
    clear_prompt();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void on_stop(int sig)
{
    int saved_errno = errno;

    (void)sig;
    cooked();
    clear_prompt();
    // SIGTSTP itself is held back until this returns, and SIGSTOP cannot be
    raise(SIGSTOP);
    continued = 1;
    errno = saved_errno;
}

static void on_resize(int sig)
{
    (void)sig;
    resized = 1;
}

static void catch(int sig, void (*fn)(int))
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = fn;
    sigemptyset(&sa.sa_mask);
    // no SA_RESTART, so that a key being waited for gives way to the signal
    sigaction(sig, &sa, NULL);
}

static int read_byte(int timeout_ms)
{
    unsigned char c;

    if (timeout_ms >= 0) {
        struct pollfd p = { tty, POLLIN, 0 };

        if (poll(&p, 1, timeout_ms) <= 0)
            return -1;
    }
    for (;;) {
        ssize_t n = read(tty, &c, 1);

        if (n == 1)
            return c;
        if (n < 0 && errno == EINTR && (resized || continued))
            return K_RESIZED;
        if (n == 0 || (n < 0 && errno != EINTR))
            return EOF;
    }
}

static int read_key(void)
{
    int c = read_byte(-1);

    if (c != '\033')
        return c;
    if ((c = read_byte(SEQUENCE_MS)) != '[' && c != 'O')
        return '\033';
    int n = 0, last;

    while ((last = read_byte(SEQUENCE_MS)) >= '0' && last <= '9')
        n = n * 10 + last - '0';
    switch (last) {
    case 'A':
        return K_UP;
    case 'B':
        return K_DOWN;
    case 'H':
        return K_HOME;
    case 'F':
        return K_END;
    case '~':
        return n == 5 ? K_PAGE_UP : n == 6 ? K_PAGE_DOWN : n == 1 || n == 7 ? K_HOME : n == 4 || n == 8 ? K_END : 0;
    }
    return 0;
}

// ---- the screen

static size_t top, bottom;  // the first line shown, and the first after the last one shown
static int used;            // the rows the lines shown take

static int text_rows(void)
{
    return rows > 1 ? rows - 1 : 1;
}

static void prompt(const char *message)
{
    char text[160];

    if (message) {
        snprintf(text, sizeof text, "%s", message);
    } else if (!have(bottom)) {
        snprintf(text, sizeof text, store_full ? "(END: no room for the rest in the temporary file)" : "(END)");
    } else if (all_read) {
        snprintf(text, sizeof text, "--More--(%d%%)", (int)(bottom * 100 / nlines));
    } else {
        snprintf(text, sizeof text, "--More--");
    }
    // one row, or the screen would scroll
    if ((int)strlen(text) >= cols)
        text[cols > 1 ? cols - 1 : 0] = 0;
    outs("\r\033[K\033[7m");
    outs(text);
    outs("\033[0m");
    flush_out();
}

// Shows the lines from top, from the top of the screen, or from where the cursor is.
static void draw_from(int clear)
{
    if (clear)
        outs("\033[H\033[J");
    used = 0;
    for (bottom = top; have(bottom); bottom++) {
        int r = rows_of(bottom);

        if (used && used + r > text_rows())
            break;
        show(line_at(bottom), text_rows() - used, 1);
        outs("\r\n");
        used += r < text_rows() - used ? r : text_rows() - used;
    }
}

static void draw(void)
{
    draw_from(1);
}

// One more line at the bottom, the others scrolled up to make room.
static void line_down(void)
{
    if (!have(bottom))
        return;
    int r = rows_of(bottom);

    outs("\r\033[K");
    show(line_at(bottom), text_rows(), 1);
    outs("\r\n");
    bottom++;
    used += r;
    while (used > text_rows() && top + 1 < bottom)
        used -= rows_of(top++);
}

// The line that puts the last lines of the text at the bottom of the screen.
static size_t last_top(void)
{
    size_t t;
    int n = 0;

    while (read_line())
        ;
    for (t = nlines; t > 0 && n + rows_of(t - 1) <= text_rows(); t--)
        n += rows_of(t - 1);
    return t;
}

static size_t back(size_t from, int count_rows)
{
    int n = 0;

    while (from > 0 && n + rows_of(from - 1) <= count_rows)
        n += rows_of(--from);
    return from;
}

// ---- searching

static regex_t pattern;
static int have_pattern;

static int matches(size_t i)
{
    static char *text;
    static size_t size;
    size_t n = 0;
    int c, sgr;

    // without its escape sequences, which a search should not see
    for (off_t at = line_at(i); (c = char_at(at)) >= 0;) {
        if (c == '\033') {
            at += escape_length(at, &sgr);
            continue;
        }
        if (n + 1 >= size) {
            size_t bigger = size ? size * 2 : 256;
            char *grown = realloc(text, bigger);

            // of a line longer than there is memory for, the beginning is searched
            if (!grown)
                break;
            text = grown;
            size = bigger;
        }
        text[n++] = (char)c;
        at++;
    }
    if (!size)
        return regexec(&pattern, "", 0, NULL, 0) == 0;
    text[n] = 0;
    return regexec(&pattern, text, 0, NULL, 0) == 0;
}

// Finds the next line, or the one before, that matches; returns whether there was one.
static int find(int forward)
{
    if (!have_pattern)
        return 0;
    if (forward) {
        for (size_t i = top + 1; have(i); i++)
            if (matches(i)) {
                top = i;
                return 1;
            }
    } else {
        for (size_t i = top; i-- > 0;)
            if (matches(i)) {
                top = i;
                return 1;
            }
    }
    return 0;
}

// Reads the text to search for on the bottom row. Returns 0 if given up.
static int read_pattern(void)
{
    char text[128];
    size_t n = 0;

    outs("\r\033[K/");
    flush_out();
    for (;;) {
        int c = read_key();

        if (c == '\r' || c == '\n')
            break;
        if (c == EOF || c == '\033' || c == KEY_CTRL('G') || c == K_RESIZED)
            return 0;
        if ((c == 0x7f || c == '\b') && n) {
            // a character in UTF-8 is taken off whole
            while (n && (text[--n] & 0xc0) == 0x80)
                ;
            outs("\b \b");
        } else if ((c == 0x7f || c == '\b') && !n) {
            return 0;
        } else if (c >= ' ' && c < 0x100 && n < sizeof text - 1) {
            char ch = (char)c;

            text[n++] = ch;
            out(&ch, 1);
        }
        flush_out();
    }
    text[n] = 0;
    if (!n)
        return have_pattern;

    int flags = REG_EXTENDED | REG_NOSUB, capitals = 0;

    for (size_t i = 0; i < n; i++)
        capitals |= isupper((unsigned char)text[i]) != 0;
    if (!capitals)
        flags |= REG_ICASE;
    if (have_pattern)
        regfree(&pattern);
    have_pattern = regcomp(&pattern, text, flags) == 0;
    if (!have_pattern) {
        prompt("Not a regular expression");
        read_key();
    }
    return have_pattern;
}

// ---- the whole

// Copies the input as it is, for output that is not to a terminal.
static void stream(void)
{
    char buffer[1024];
    size_t n;

    while ((n = read_input(buffer, sizeof buffer)))
        out(buffer, n);
    flush_out();
}

static void copy_all(void)
{
    int c;

    for (size_t i = 0; have(i); i++) {
        for (off_t at = line_at(i); (c = char_at(at)) >= 0; at++) {
            char ch = (char)c;

            out(&ch, 1);
        }
        outs("\n");
    }
    flush_out();
}

static int page(void)
{
    // what fits on the screen is shown as it is
    int total = 0;

    for (size_t i = 0; total <= text_rows() && have(i); i++)
        total += rows_of(i);
    if (all_read && total <= text_rows()) {
        copy_all();
        return 0;
    }

    tty = open("/dev/tty", O_RDONLY);
    if (tty < 0 || tcgetattr(tty, &saved_modes) < 0) {
        copy_all();
        return 0;
    }
    catch(SIGINT, on_end);
    catch(SIGTERM, on_end);
    catch(SIGHUP, on_end);
    catch(SIGQUIT, on_end);
    catch(SIGTSTP, on_stop);
    catch(SIGWINCH, on_resize);
    uncooked();

    // the first screen is written as any output would be, from where the cursor is
    top = 0;
    draw_from(0);
    const char *message = NULL;

    for (;;) {
        prompt(message);
        message = NULL;

        int c = read_key(), half = text_rows() / 2 > 0 ? text_rows() / 2 : 1;

        if (c == K_RESIZED) {
            if (continued) {
                continued = 0;
                uncooked();
            }
            if (resized) {
                resized = 0;
                measure();
            }
            draw();
            continue;
        }
        switch (c) {
        case EOF:
        case 'q':
        case 'Q':
            goto done;
        case ' ':
        case 'f':
        case KEY_CTRL('F'):
        case KEY_CTRL('V'):
        case K_PAGE_DOWN:
            if (!have(bottom)) {
                if (c == ' ')
                    goto done;
                break;
            }
            top = bottom;
            draw();
            break;
        case '\r':
        case '\n':
        case 'j':
        case 'e':
        case KEY_CTRL('N'):
        case KEY_CTRL('E'):
        case K_DOWN:
            line_down();
            break;
        case 'd':
        case KEY_CTRL('D'):
            for (int i = 0; i < half; i++)
                line_down();
            break;
        case 'b':
        case KEY_CTRL('B'):
        case K_PAGE_UP:
            top = back(top, text_rows());
            draw();
            break;
        case 'k':
        case 'y':
        case KEY_CTRL('P'):
        case KEY_CTRL('Y'):
        case K_UP:
            if (top) {
                top--;
                draw();
            }
            break;
        case 'u':
        case KEY_CTRL('U'):
            top = back(top, half);
            draw();
            break;
        case 'g':
        case '<':
        case K_HOME:
            top = 0;
            draw();
            break;
        case 'G':
        case '>':
        case K_END:
            top = last_top();
            draw();
            break;
        case '/':
            if (read_pattern()) {
                if (find(1))
                    draw();
                else
                    message = "Not found";
            }
            break;
        case 'n':
        case 'N':
            if (!have_pattern)
                message = "Nothing to search for yet";
            else if (find(c == 'n'))
                draw();
            else
                message = "Not found";
            break;
        case KEY_CTRL('L'):
            draw();
            break;
        default:
            break;
        }
    }
done:
    outs("\r\033[K");
    flush_out();
    cooked();
    return 0;
}

int main(int argc, char **argv)
{
    static char *standard_input[] = { "-" };

    files = argc > 1 ? argv + 1 : standard_input;
    nfiles = argc > 1 ? argc - 1 : 1;
    if (argc == 1 && isatty(0)) {
        fprintf(stderr, "usage: more [FILE...]\n");
        return 2;
    }
    // with nowhere to keep the text there is no going back through it, but it can be shown
    if (!isatty(1) || open_store() < 0) {
        stream();
        return 0;
    }
    measure();
    return page();
}
