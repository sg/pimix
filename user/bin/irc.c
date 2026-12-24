// irc: talks on Internet Relay Chat, with a window for the server and one for each channel or
// person.
//
// From the top, the screen has the window's title, what has been said, a bar of all the windows,
// and the line being typed. It is drawn with sequences that the PicoCalc's screen, a VT100 and
// xterm have in common. The connection is made by tls, or by nc if it is not to be encrypted, so
// that nothing here waits for the network while there are keys to act on.

// for strcasestr()
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define WINDOWS 16
#define NAME    64
#define TOPIC   200
// The longest line that can be typed. A message may have 512 bytes, of which the server needs
// some to say who it is from.
#define TYPED   400
#define RECALL  8
#define MESSAGE 1024
// a line as it is shown: the time, who said it, and the text
#define SHOWN   (MESSAGE + NAME + 16)
// what the second row of a line and those after it are moved in by, which is the time's width
#define INDENT  6
#define ROWS_MAX 128

#define SERVER  0

extern char **environ;

struct window {
    char name[NAME];
    char topic[TOPIC];
    uint8_t used, joined;
    // 1 when something has been said since the window was last shown, 2 when to this user
    uint8_t unread;
    // whether the names of those in the channel were asked for, or are only to be counted
    uint8_t naming;
    unsigned people;
    // how many rows above the end it is scrolled to
    int back;
};

enum kind { SAID, OWN, MENTION, ACTION, NOTICE, INFO, TROUBLE };

// What a line in `kept` begins with. After it come the name of who said it and the text, each
// ended by a zero, and then the size again, to go back by.
struct record {
    uint16_t size;
    uint8_t window, kind, hour, minute;
};

static struct window windows[WINDOWS];
static int current;

// the lines of all the windows, oldest first
static char *kept;
static size_t kept_size, kept_length;

static int rows = 24, cols = 80;
static struct termios saved_modes;
static int modes_saved;
static volatile sig_atomic_t resized, stop;

static char nick[NAME];
static const char *host, *port;
static int plain, unchecked;
// channels to join once the server has let us in, from the command line
static char **first_channels;

// the program that has the connection, and the pipes to it and from it
static pid_t link_pid;
static int link_to = -1, link_from = -1;
static int registered, pinged;
static time_t heard, registered_at, retry_at, quit_at;
static int retry_delay = 5;

static char typed[TYPED + 1], recall[RECALL][TYPED + 1];
static size_t typed_length, typed_at;
static int recall_count, recall_at;

static const char *const help[] = {
    "/join CHANNEL        talk in a channel",
    "/part                leave this window",
    "/msg NICK TEXT       talk to one person",
    "/me TEXT             say what you are doing",
    "/nick NAME           change your nickname",
    "/names               who is in this channel",
    "/topic [TEXT]        show or set the topic",
    "/whois NICK          who someone is",
    "/connect             connect again",
    "/raw TEXT            send TEXT to the server",
    "/quit [TEXT]         leave",
    "Ctrl-N, Ctrl-P       next, previous window",
    "Alt-1 to Alt-9       window 1 to 9",
    "Page Up, Page Down   scroll",
    "Tab                  complete a nickname",
};

// ---- text

// The bytes of the UTF-8 character at s, or 0 if it is not a whole and valid one.
static int character(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = p[0] < 0x80 ? 1 : p[0] >= 0xc2 && p[0] < 0xe0 ? 2 : (p[0] & 0xf0) == 0xe0 ? 3 : p[0] >= 0xf0 && p[0] < 0xf5 ? 4 : 0;

    for (int i = 1; i < n; i++)
        if ((p[i] & 0xc0) != 0x80)
            return 0;
    return n;
}

// The same, but 1 for a byte that is no part of one, such as what is left of a character where a
// text was cut.
static size_t step(const char *s)
{
    int n = character(s);

    return n ? (size_t)n : 1;
}

static int columns(const char *s, size_t n)
{
    int count = 0;

    for (size_t i = 0; i < n; i++)
        count += ((unsigned char)s[i] & 0xc0) != 0x80;
    return count;
}

// Copies what someone else wrote, without anything that would act on the terminal: control
// characters go, and with them the codes other clients use for colours and bold.
static void clean(char *to, size_t size, const char *from)
{
    size_t at = 0;

    while (*from && at + 5 < size) {
        unsigned char c = (unsigned char)*from;
        int n = character(from);

        if (c == 3) {
            // a colour is one or two digits, and another after a comma for the background
            from++;
            for (int i = 0; i < 2 && isdigit((unsigned char)*from); i++)
                from++;
            if (*from == ',' && isdigit((unsigned char)from[1])) {
                from++;
                for (int i = 0; i < 2 && isdigit((unsigned char)*from); i++)
                    from++;
            }
        } else if (c == '\t') {
            to[at++] = ' ';
            from++;
        } else if (c < 32 || c == 127) {
            from++;
        } else if (!n) {
            to[at++] = '?';
            from++;
        } else {
            // the control characters above 127, which some terminals act on too
            if (!(c == 0xc2 && (unsigned char)from[1] < 0xa0)) {
                memmove(to + at, from, (size_t)n);
                at += (size_t)n;
            }
            from += n;
        }
    }
    to[at] = 0;
}

static int is_channel(const char *name)
{
    return *name && strchr("#&+!", *name);
}

// Whether the text has this user's nickname in it as a word.
static int is_mentioned(const char *text)
{
    size_t n = strlen(nick);

    for (const char *p = text; (p = strcasestr(p, nick)); p++) {
        int before = p > text && (isalnum((unsigned char)p[-1]) || p[-1] == '_');

        if (!before && !isalnum((unsigned char)p[n]) && p[n] != '_')
            return 1;
    }
    return 0;
}

// ---- the lines that are kept

static struct record record_at(size_t at)
{
    struct record r;

    memcpy(&r, kept + at, sizeof r);
    return r;
}

// Where the line before the one at `at` begins; there must be one.
static size_t before(size_t at)
{
    uint16_t size;

    memcpy(&size, kept + at - sizeof size, sizeof size);
    return at - size;
}

static void keep(int window, enum kind kind, const char *who, const char *text)
{
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    size_t who_size = strlen(who) + 1, text_size = strlen(text) + 1;
    struct record r = { (uint16_t)(sizeof r + who_size + text_size + sizeof r.size), (uint8_t)window, (uint8_t)kind,
                        (uint8_t)t->tm_hour, (uint8_t)t->tm_min };
    char *p;

    if (kept_length + r.size > kept_size) {
        size_t cut = 0;

        // a quarter goes at once, so that this is not done for every line
        while (cut < kept_length && cut < kept_size / 4)
            cut += record_at(cut).size;
        memmove(kept, kept + cut, kept_length - cut);
        kept_length -= cut;
    }
    p = kept + kept_length;
    memcpy(p, &r, sizeof r);
    memcpy(p + sizeof r, who, who_size);
    memcpy(p + sizeof r + who_size, text, text_size);
    memcpy(p + r.size - sizeof r.size, &r.size, sizeof r.size);
    kept_length += r.size;
}

static void forget(int window)
{
    size_t to = 0;

    for (size_t at = 0; at < kept_length;) {
        struct record r = record_at(at);

        if (r.window != window) {
            memmove(kept + to, kept + at, r.size);
            to += r.size;
        }
        at += r.size;
    }
    kept_length = to;
}

static int is_speech(const struct record *r)
{
    return r->kind == SAID || r->kind == MENTION || r->kind == ACTION;
}

static int has_spoken(int window, const char *who)
{
    for (size_t at = 0; at < kept_length; at += record_at(at).size) {
        struct record r = record_at(at);

        if (r.window == window && is_speech(&r) && !strcasecmp(kept + at + sizeof r, who))
            return 1;
    }
    return 0;
}

// ---- the screen

// A line as it is shown, and where its rows begin.
struct layout {
    char text[SHOWN];
    size_t body, length;
    enum kind kind;
    const char *who;
    int count;
    size_t start[ROWS_MAX + 1];
};

static void lay_out(struct layout *l, size_t at)
{
    static const char *const forms[] = {
        [SAID] = "%02d:%02d <%s> ", [OWN] = "%02d:%02d <%s> ", [MENTION] = "%02d:%02d <%s> ", [ACTION] = "%02d:%02d * %s ",
        [NOTICE] = "%02d:%02d -%s- ", [INFO] = "%02d:%02d %s", [TROUBLE] = "%02d:%02d %s",
    };
    struct record r = record_at(at);
    const char *text;
    size_t p = 0;

    l->who = kept + at + sizeof r;
    text = l->who + strlen(l->who) + 1;
    l->kind = r.kind;
    l->body = (size_t)snprintf(l->text, sizeof l->text, forms[r.kind], r.hour, r.minute, l->who);
    l->length = l->body + (size_t)snprintf(l->text + l->body, sizeof l->text - l->body, "%s", text);
    l->count = 0;
    while (l->count < ROWS_MAX) {
        int room = l->count ? cols - INDENT : cols;
        size_t end = p, space = 0;

        l->start[l->count++] = p;
        while (l->text[end] && room--) {
            if (l->text[end] == ' ' && end > p)
                space = end;
            end += step(l->text + end);
        }
        if (!l->text[end])
            break;
        // a word that is longer than a row is cut where it is
        if (space && columns(l->text + space + 1, strcspn(l->text + space + 1, " ")) > cols - INDENT)
            space = 0;
        p = l->text[end] == ' ' || !space ? end : space;
        while (l->text[p] == ' ')
            p++;
        if (!l->text[p])
            break;
    }
    l->start[l->count] = l->length;
}

static const char *colour_of(const char *who)
{
    static const char *const colours[] = { "\033[92m", "\033[93m", "\033[95m", "\033[96m", "\033[32m", "\033[36m" };
    unsigned sum = 0;

    while (*who)
        sum = sum * 31 + (unsigned)tolower((unsigned char)*who++);
    return colours[sum % (sizeof colours / sizeof colours[0])];
}

// Writes one row of a line where the cursor is. Here and below, the row is cleared first: after a
// character in the last column, clearing to the end would take that character away.
static void draw_row(const struct layout *l, int row)
{
    static const char *const bodies[] = {
        [SAID] = "", [OWN] = "", [MENTION] = "\033[93m", [ACTION] = "", [NOTICE] = "\033[96m", [INFO] = "\033[36m",
        [TROUBLE] = "\033[91m",
    };
    size_t from = l->start[row], to = l->start[row + 1];
    const struct { size_t end; const char *colour; } parts[] = {
        { INDENT, "" },
        { l->body, l->kind == OWN ? "\033[1m" : colour_of(l->who) },
        { l->length, bodies[l->kind] },
    };

    while (to > from && l->text[to - 1] == ' ')
        to--;
    fputs("\033[K", stdout);
    if (row)
        printf("%*s", INDENT, "");
    for (int i = 0; i < 3; i++) {
        size_t end = parts[i].end < to ? parts[i].end : to;

        if (from < end) {
            printf("%s%.*s\033[m", parts[i].colour, (int)(end - from), l->text + from);
            from = end;
        }
    }
}

static void draw_lines(void)
{
    static struct layout l;
    struct window *w = &windows[current];
    int y = rows - 2, skip = w->back, total = 0;

    for (size_t at = kept_length; at > 0 && y >= 2;) {
        at = before(at);
        if (record_at(at).window != current)
            continue;
        lay_out(&l, at);
        total += l.count;
        for (int row = l.count - 1; row >= 0 && y >= 2; row--) {
            if (skip) {
                skip--;
                continue;
            }
            printf("\033[%d;1H", y--);
            draw_row(&l, row);
        }
    }
    if (y >= 2 && w->back) {
        // scrolled past the oldest line
        w->back = total > rows - 3 ? total - (rows - 3) : 0;
        draw_lines();
        return;
    }
    while (y >= 2)
        printf("\033[%d;1H\033[K", y--);
}

// Writes text that is cut to the columns there are; returns how many it took.
static int put_cut(const char *text, int room)
{
    size_t n = 0;
    int used = 0;

    while (text[n] && used < room) {
        n += step(text + n);
        used++;
    }
    fwrite(text, 1, n, stdout);
    return used;
}

#define BAR "\033[m\033[97;44m"

static void draw_title(void)
{
    struct window *w = &windows[current];
    int room = cols;

    printf("\033[1;1H" BAR "\033[K");
    room -= put_cut(" ", room);
    room -= put_cut(current == SERVER ? host : w->name, room);
    if (current == SERVER && !registered)
        room -= put_cut(" (not connected)", room);
    else if (is_channel(w->name) && !w->joined)
        room -= put_cut(" (not joined)", room);
    if (w->topic[0]) {
        room -= put_cut("  ", room);
        put_cut(w->topic, room);
    }
    fputs("\033[m", stdout);
}

static int tab_text(int n, char *to, size_t size)
{
    static const char marks[] = { 0, '+', '!' };
    struct window *w = &windows[n];

    snprintf(to, size, " %d:%s%.1s ", n + 1, n == SERVER ? "server" : w->name, &marks[w->unread]);
    return columns(to, strlen(to));
}

static void draw_bar(void)
{
    char text[NAME + 16];
    int first = 0, room = cols, width = 0;

    // so many are left out at the front that the current one can be seen
    for (int i = 0; i <= current; i++)
        if (windows[i].used)
            width += tab_text(i, text, sizeof text);
    while (first < current && width > cols - (first ? 1 : 0)) {
        if (windows[first].used)
            width -= tab_text(first, text, sizeof text);
        first++;
    }
    printf("\033[%d;1H" BAR "\033[K", rows - 1);
    if (first)
        room -= put_cut("<", room);
    for (int i = first; i < WINDOWS && room > 0; i++) {
        if (!windows[i].used)
            continue;
        tab_text(i, text, sizeof text);
        fputs(i == current ? "\033[7m" : windows[i].unread == 2 ? "\033[93m" : "", stdout);
        room -= put_cut(text, room);
        fputs(BAR, stdout);
    }
    fputs("\033[m", stdout);
    if (windows[current].back && cols > 20)
        printf("\033[%d;%dH\033[93;44m more below \033[m", rows - 1, cols - 11);
}

static void draw_typed(void)
{
    int room = cols - 3, at = columns(typed, typed_at), left = 0;
    size_t from = 0;

    // a line that is too long is shown from half a screen further on, as often as it takes
    while (at - left > room)
        left += room / 2;
    for (int i = 0; i < left; i++)
        from += step(typed + from);
    printf("\033[%d;1H\033[K%s ", rows, left ? "<" : ">");
    put_cut(typed + from, room + 1);
    printf("\033[%d;%dH", rows, at - left + 3);
}

static void draw_all(void)
{
    draw_title();
    draw_lines();
    draw_bar();
}

static void measure(void)
{
    struct winsize ws;

    // a serial port does not know, and then it is taken to be a VT100's
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row && ws.ws_col) {
        rows = ws.ws_row;
        cols = ws.ws_col;
    }
    if (rows < 5)
        rows = 5;
    if (cols < INDENT * 2)
        cols = INDENT * 2;
}

static void show(int window)
{
    current = window;
    windows[window].unread = 0;
    draw_all();
}

// Adds a line to a window. The strings are this program's own or have been through clean().
static void add(int window, enum kind kind, const char *who, const char *text)
{
    static struct layout l;
    struct window *w = &windows[window];
    int unread = kind == MENTION ? 2 : kind == INFO || kind == OWN ? 0 : 1;

    // whatever someone says in private is to this user
    if (unread && window != SERVER && !is_channel(w->name))
        unread = 2;
    keep(window, kind, who, text);
    if (window != current) {
        if (unread > w->unread) {
            w->unread = (uint8_t)unread;
            draw_bar();
        }
        return;
    }
    lay_out(&l, before(kept_length));
    if (w->back) {
        // what is being read stays where it is
        w->back += l.count;
        return;
    }
    printf("\033[2;%dr", rows - 2);
    for (int row = 0; row < l.count; row++) {
        printf("\033[%d;1H\n", rows - 2);
        draw_row(&l, row);
    }
    fputs("\033[r", stdout);
}

__attribute__((format(printf, 3, 4))) static void tell(int window, enum kind kind, const char *form, ...)
{
    static char text[MESSAGE];
    va_list args;

    va_start(args, form);
    vsnprintf(text, sizeof text, form, args);
    va_end(args);
    add(window, kind, "", text);
}

// ---- windows

static int find(const char *name)
{
    for (int i = SERVER + 1; i < WINDOWS; i++)
        if (windows[i].used && !strcasecmp(windows[i].name, name))
            return i;
    return -1;
}

// The window for a channel or person, made if there is none; -1 if there are too many.
static int window_for(const char *name)
{
    int n = find(name);

    if (n >= 0)
        return n;
    for (n = SERVER + 1; n < WINDOWS; n++)
        if (!windows[n].used) {
            memset(&windows[n], 0, sizeof windows[n]);
            windows[n].used = 1;
            snprintf(windows[n].name, sizeof windows[n].name, "%s", name);
            draw_bar();
            return n;
        }
    tell(current, TROUBLE, "There are too many windows; leave one with /part");
    return -1;
}

static void close_window(int n)
{
    int to = n;

    forget(n);
    windows[n].used = 0;
    while (!windows[to].used)
        to--;
    show(to);
}

static void step_window(int by)
{
    int n = current;

    do
        n = (n + by + WINDOWS) % WINDOWS;
    while (!windows[n].used);
    if (n != current)
        show(n);
}

// ---- the connection

__attribute__((format(printf, 1, 2))) static void transmit(const char *form, ...)
{
    char line[512];
    va_list args;
    size_t n, done = 0;

    if (link_to < 0)
        return;
    va_start(args, form);
    vsnprintf(line, sizeof line - 2, form, args);
    va_end(args);
    n = strcspn(line, "\r\n");
    line[n++] = '\r';
    line[n++] = '\n';
    while (done < n) {
        ssize_t wrote = write(link_to, line + done, n - done);

        // the end of the connection is noticed where it is read
        if (wrote < 0 && errno != EINTR)
            return;
        if (wrote > 0)
            done += (size_t)wrote;
    }
}

static void hang_up(void)
{
    if (!link_pid)
        return;
    close(link_to);
    close(link_from);
    link_to = link_from = -1;
    kill(link_pid, SIGTERM);
    while (waitpid(link_pid, NULL, 0) < 0 && errno == EINTR)
        ;
    link_pid = 0;
    registered = 0;
}

static void dial(void)
{
    char *argv[5];
    posix_spawn_file_actions_t actions;
    const char *password = getenv("IRCPASS");
    int in[2], out[2], n = 0, err;

    argv[n++] = plain ? "nc" : "tls";
    if (unchecked && !plain)
        argv[n++] = "-k";
    argv[n++] = (char *)host;
    argv[n++] = (char *)port;
    argv[n] = NULL;

    retry_at = 0;
    tell(SERVER, INFO, "Connecting to %s, port %s%s", host, port, plain ? ", without encryption" : "");
    if (pipe(in) < 0) {
        tell(SERVER, TROUBLE, "%s", strerror(errno));
        return;
    }
    if (pipe(out) < 0) {
        tell(SERVER, TROUBLE, "%s", strerror(errno));
        close(in[0]);
        close(in[1]);
        return;
    }
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in[0], 0);
    posix_spawn_file_actions_adddup2(&actions, out[1], 1);
    // what it has to say goes into the server's window, as it would spoil the screen
    posix_spawn_file_actions_adddup2(&actions, out[1], 2);
    for (int i = 0; i < 2; i++) {
        posix_spawn_file_actions_addclose(&actions, in[i]);
        posix_spawn_file_actions_addclose(&actions, out[i]);
    }
    err = posix_spawnp(&link_pid, argv[0], &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(in[0]);
    close(out[1]);
    link_to = in[1];
    link_from = out[0];
    if (err) {
        link_pid = 0;
        close(link_to);
        close(link_from);
        link_to = link_from = -1;
        tell(SERVER, TROUBLE, "%s: %s", argv[0], strerror(err));
        return;
    }
    heard = time(NULL);
    pinged = 0;
    if (password && *password)
        transmit("PASS %s", password);
    transmit("NICK %s", nick);
    transmit("USER %s 0 * :%s", nick, nick);
}

static void lost(const char *why)
{
    int was_in = registered;
    time_t now = time(NULL);

    hang_up();
    for (int i = SERVER + 1; i < WINDOWS; i++)
        windows[i].people = 0;
    if (quit_at) {
        stop = 1;
        return;
    }
    if (was_in) {
        // a server that lets us in and throws us out again is left alone for longer each time
        retry_delay = now - registered_at > 60 ? 10 : retry_delay < 300 ? retry_delay * 2 : retry_delay;
        retry_at = now + retry_delay;
        tell(current, TROUBLE, "%s; trying again in %d seconds", why, retry_delay);
    } else if (registered_at) {
        retry_delay = retry_delay < 300 ? retry_delay * 2 : retry_delay;
        retry_at = now + retry_delay;
        tell(SERVER, TROUBLE, "%s; trying again in %d seconds", why, retry_delay);
    } else {
        tell(SERVER, TROUBLE, "%s; /connect tries again, /quit leaves", why);
    }
    draw_title();
}

// ---- what the server sends

// The parameters from the one numbered `from`, with spaces between them.
static const char *joined(char **param, int count, int from)
{
    static char text[MESSAGE];
    size_t at = 0;

    text[0] = 0;
    for (int i = from; i < count && at < sizeof text; i++)
        at += (size_t)snprintf(text + at, sizeof text - at, "%s%s", i > from ? " " : "", param[i]);
    return text;
}

static void welcome(const char *name)
{
    registered = 1;
    registered_at = time(NULL);
    snprintf(nick, sizeof nick, "%s", name);
    tell(SERVER, INFO, "Connected as %s. /join CHANNEL to talk, /help for more", nick);
    for (int i = SERVER + 1; i < WINDOWS; i++)
        if (windows[i].used && windows[i].joined)
            transmit("JOIN %s", windows[i].name);
    for (; first_channels && *first_channels; first_channels++)
        transmit("JOIN %s%s", is_channel(*first_channels) ? "" : "#", *first_channels);
    draw_title();
}

static void message(const char *from, const char *to, char *text, int notice)
{
    enum kind kind = notice ? NOTICE : SAID;
    int window;

    if (text[0] == 1) {
        // a request to the program and not to the person, of which only this one is common
        if (strncmp(text + 1, "ACTION ", 7) || notice)
            return;
        text += 8;
        text[strcspn(text, "\001")] = 0;
        kind = ACTION;
    }
    if (is_channel(to))
        window = find(to);
    else
        window = notice ? find(from) : window_for(from);
    if (window < 0)
        window = SERVER;
    if (kind == SAID && is_channel(to) && is_mentioned(text))
        kind = MENTION;
    clean(text, strlen(text) + 6, text);
    add(window, kind, from, text);
}

// Shows that someone came or went, in the windows where they have said something: in a large
// channel the rest would be most of what is on the screen.
__attribute__((format(printf, 3, 4))) static void moved(const char *who, int window, const char *form, ...)
{
    char text[MESSAGE];
    va_list args;

    va_start(args, form);
    vsnprintf(text, sizeof text, form, args);
    va_end(args);
    for (int i = SERVER + 1; i < WINDOWS; i++)
        if (windows[i].used && (window < 0 || i == window) && has_spoken(i, who))
            add(i, INFO, "", text);
}

static void numeric(int code, char **param, int count)
{
    int window;

    switch (code) {
    case 1:
        welcome(param[0]);
        return;
    // what the server can do, and how many are on it
    case 2: case 3: case 4: case 5: case 250: case 251: case 252: case 253: case 254: case 255: case 265: case 266:
    // when a channel was made and its topic set, and the start and end of texts and lists
    case 329: case 333: case 318: case 369: case 375: case 376:
        return;
    case 372:
        tell(SERVER, INFO, "%s", joined(param, count, 1));
        return;
    case 331:
    case 332:
        window = count > 2 ? find(param[1]) : -1;
        if (window < 0)
            return;
        snprintf(windows[window].topic, sizeof windows[window].topic, "%s", code == 332 ? param[2] : "");
        // cutting it may have left part of a character at the end
        clean(windows[window].topic, sizeof windows[window].topic, windows[window].topic);
        tell(window, INFO, code == 332 ? "Topic: %s" : "%s", param[2]);
        if (window == current)
            draw_title();
        return;
    case 353:
        window = count > 3 ? find(param[2]) : -1;
        if (window < 0)
            return;
        if (windows[window].naming)
            tell(window, INFO, "%s", param[3]);
        for (const char *p = param[3]; *p; p += strspn(p, " ")) {
            windows[window].people++;
            p += strcspn(p, " ");
        }
        return;
    case 366:
        window = count > 1 ? find(param[1]) : -1;
        if (window < 0)
            return;
        tell(window, INFO, windows[window].people == 1 ? "%u person is here" : "%u people are here", windows[window].people);
        windows[window].people = 0;
        windows[window].naming = 0;
        return;
    case 432:
    case 433:
        if (registered || code == 432 || strlen(nick) + 2 > sizeof nick) {
            tell(current, TROUBLE, "%s: choose another with /nick", joined(param, count, 1));
            return;
        }
        tell(SERVER, INFO, "%s is taken, trying %s_", nick, nick);
        strcat(nick, "_");
        transmit("NICK %s", nick);
        return;
    }
    window = count > 1 ? find(param[1]) : -1;
    if (window < 0)
        window = code < 300 ? SERVER : current;
    tell(window, code >= 400 && code < 600 ? TROUBLE : INFO, "%s", joined(param, count, count > 1 ? 1 : 0));
}

static void act_on(char *line)
{
    char nobody[1] = "", *param[16], *from = nobody, *command, *p = line;
    int count = 0, window, mine;

    // a complaint from the program that has the connection
    if (!strncmp(line, "tls: ", 5) || !strncmp(line, "nc: ", 4)) {
        tell(SERVER, TROUBLE, "%s", line);
        return;
    }
    if (*p == ':') {
        from = p + 1;
        p += strcspn(p, " ");
        if (*p)
            *p++ = 0;
        from[strcspn(from, "!")] = 0;
    }
    p += strspn(p, " ");
    command = p;
    p += strcspn(p, " ");
    while (*p && count < 15) {
        *p++ = 0;
        p += strspn(p, " ");
        if (*p == ':') {
            param[count++] = p + 1;
            break;
        }
        if (*p)
            param[count++] = p;
        p += strcspn(p, " ");
    }
    // Everything but what has been said is cleaned here. That may have a mark at its start which
    // message() has to see.
    clean(from, strlen(from) + 6, from);
    if (strcmp(command, "PRIVMSG") && strcmp(command, "NOTICE"))
        for (int i = 0; i < count; i++)
            clean(param[i], strlen(param[i]) + 6, param[i]);
    mine = !strcasecmp(from, nick);

    if (isdigit((unsigned char)command[0])) {
        if (count)
            numeric(atoi(command), param, count);
    } else if (!strcmp(command, "PING")) {
        transmit("PONG :%s", count ? param[0] : "");
    } else if (!strcmp(command, "ERROR")) {
        tell(SERVER, TROUBLE, "%s", joined(param, count, 0));
    } else if (!strcmp(command, "QUIT")) {
        moved(from, -1, "%s has left IRC (%s)", from, count ? param[0] : "");
    } else if (!count) {
        return;
    } else if (!strcmp(command, "PRIVMSG") || !strcmp(command, "NOTICE")) {
        if (count > 1)
            message(from, param[0], param[1], command[0] == 'N');
    } else if (!strcmp(command, "JOIN")) {
        if (mine) {
            int known = find(param[0]) >= 0;

            window = window_for(param[0]);
            if (window < 0) {
                transmit("PART %s", param[0]);
                return;
            }
            windows[window].joined = 1;
            windows[window].people = 0;
            if (!known)
                show(window);
            tell(window, INFO, "You are in %s", param[0]);
            if (window == current)
                draw_title();
        } else {
            moved(from, find(param[0]), "%s has come back", from);
        }
    } else if (!strcmp(command, "PART")) {
        window = find(param[0]);
        if (window < 0)
            return;
        if (mine) {
            windows[window].joined = 0;
            tell(window, TROUBLE, "You are no longer in %s", param[0]);
            if (window == current)
                draw_title();
        } else {
            moved(from, window, "%s has left", from);
        }
    } else if (!strcmp(command, "KICK") && count > 1) {
        window = find(param[0]);
        if (window < 0)
            return;
        if (!strcasecmp(param[1], nick)) {
            windows[window].joined = 0;
            tell(window, TROUBLE, "%s has put you out: %s", from, count > 2 ? param[2] : "");
            if (window == current)
                draw_title();
        } else {
            tell(window, INFO, "%s has put %s out: %s", from, param[1], count > 2 ? param[2] : "");
        }
    } else if (!strcmp(command, "NICK")) {
        if (mine) {
            snprintf(nick, sizeof nick, "%s", param[0]);
            tell(current, INFO, "You are now %s", nick);
            return;
        }
        moved(from, -1, "%s is now %s", from, param[0]);
        window = find(from);
        if (window >= 0 && find(param[0]) < 0) {
            snprintf(windows[window].name, sizeof windows[window].name, "%s", param[0]);
            draw_title();
            draw_bar();
        }
    } else if (!strcmp(command, "TOPIC") && count > 1) {
        window = find(param[0]);
        if (window < 0)
            return;
        snprintf(windows[window].topic, sizeof windows[window].topic, "%s", param[1]);
        clean(windows[window].topic, sizeof windows[window].topic, windows[window].topic);
        tell(window, INFO, "%s has set the topic: %s", from, param[1]);
        if (window == current)
            draw_title();
    } else if (!strcmp(command, "INVITE") && count > 1) {
        tell(current, INFO, "%s invites you: /join %s", from, param[1]);
    } else if (!strcmp(command, "MODE")) {
        window = find(param[0]);
        if (window >= 0)
            tell(window, INFO, "%s sets %s", from, joined(param, count, 1));
    }
}

static void receive(void)
{
    // clean() may write a few bytes past the end of the last parameter
    static char line[MESSAGE + 8];
    static size_t length;
    static int skipping;
    char buf[512];
    ssize_t n = read(link_from, buf, sizeof buf);

    if (n < 0 && errno == EINTR)
        return;
    if (n <= 0) {
        length = 0;
        skipping = 0;
        lost("The connection has ended");
        return;
    }
    heard = time(NULL);
    pinged = 0;
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            line[length] = 0;
            line[strcspn(line, "\r")] = 0;
            if (!skipping && line[0])
                act_on(line);
            length = 0;
            skipping = 0;
            // it may have been the last thing this connection had to say
            if (link_from < 0)
                return;
        } else if (length < MESSAGE - 1) {
            line[length++] = buf[i];
        } else {
            skipping = 1;
        }
    }
}

// ---- what is typed

static void say(int window, const char *text, int action)
{
    if (!registered) {
        tell(current, TROUBLE, "You are not connected yet");
        return;
    }
    if (window == SERVER) {
        tell(current, TROUBLE, "Nobody hears you here: /join a channel first");
        return;
    }
    transmit(action ? "PRIVMSG %s :\001ACTION %s\001" : "PRIVMSG %s :%s", windows[window].name, text);
    add(window, action ? ACTION : OWN, nick, text);
}

// Takes the next word off the front of the text.
static char *word(char **text)
{
    char *start = *text + strspn(*text, " ");
    char *end = start + strcspn(start, " ");

    if (*end)
        *end++ = 0;
    *text = end + strspn(end, " ");
    return start;
}

static void leave(const char *text)
{
    if (!link_pid) {
        stop = 1;
        return;
    }
    transmit("QUIT :%s", *text ? text : "Bye");
    // the server ends the connection, but is not waited for longer than this
    quit_at = time(NULL) + 2;
}

static void command(char *text)
{
    struct window *w = &windows[current];
    char *name = word(&text), *arg;

    if (!strcasecmp(name, "help")) {
        for (size_t i = 0; i < sizeof help / sizeof help[0]; i++)
            tell(current, INFO, "%s", help[i]);
        return;
    }
    if (!strcasecmp(name, "quit") || !strcasecmp(name, "exit")) {
        leave(text);
        return;
    }
    if (!strcasecmp(name, "connect")) {
        hang_up();
        dial();
        draw_title();
        return;
    }
    if (!strcasecmp(name, "part") || !strcasecmp(name, "leave") || !strcasecmp(name, "close")) {
        int window = *text ? find(word(&text)) : current;

        if (window <= SERVER) {
            tell(current, TROUBLE, "That is not a window that can be left; /quit leaves IRC");
            return;
        }
        if (windows[window].joined && registered)
            transmit("PART %s", windows[window].name);
        close_window(window);
        return;
    }
    if (!strcasecmp(name, "nick")) {
        arg = word(&text);
        if (!*arg || strlen(arg) >= sizeof nick) {
            tell(current, INFO, "You are %s; /nick NAME changes that", nick);
            return;
        }
        transmit("NICK %s", arg);
        // before the server has let us in, it does not say that it has taken the name
        if (!registered)
            strcpy(nick, arg);
        return;
    }
    if (!registered) {
        tell(current, TROUBLE, "You are not connected yet");
        return;
    }
    if (!strcasecmp(name, "join")) {
        arg = word(&text);
        if (!*arg) {
            tell(current, TROUBLE, "/join CHANNEL");
            return;
        }
        int window = find(arg);

        if (window >= 0 && windows[window].joined)
            show(window);
        else
            transmit("JOIN %s%s %s", is_channel(arg) ? "" : "#", arg, text);
    } else if (!strcasecmp(name, "msg") || !strcasecmp(name, "query")) {
        int window;

        arg = word(&text);
        window = *arg ? window_for(arg) : -1;
        if (window < 0) {
            tell(current, TROUBLE, "/msg NICK TEXT");
            return;
        }
        show(window);
        if (*text)
            say(window, text, 0);
    } else if (!strcasecmp(name, "me")) {
        if (*text)
            say(current, text, 1);
    } else if (!strcasecmp(name, "names")) {
        w->naming = 1;
        w->people = 0;
        transmit("NAMES %s", w->name);
    } else if (!strcasecmp(name, "topic")) {
        if (*text)
            transmit("TOPIC %s :%s", w->name, text);
        else
            transmit("TOPIC %s", w->name);
    } else if (!strcasecmp(name, "whois")) {
        transmit("WHOIS %s", word(&text));
    } else if (!strcasecmp(name, "raw") || !strcasecmp(name, "quote")) {
        transmit("%s", text);
    } else {
        tell(current, TROUBLE, "There is no /%s; /help lists what there is", name);
    }
}

static void set_typed(const char *text)
{
    strcpy(typed, text);
    typed_length = typed_at = strlen(typed);
}

static void enter(void)
{
    char line[TYPED + 1];

    if (!typed_length)
        return;
    strcpy(line, typed);
    if (!recall_count || strcmp(recall[0], line)) {
        memmove(recall[1], recall[0], sizeof recall - sizeof recall[0]);
        strcpy(recall[0], line);
        if (recall_count < RECALL)
            recall_count++;
    }
    recall_at = 0;
    set_typed("");
    if (windows[current].back) {
        windows[current].back = 0;
        draw_lines();
        draw_bar();
    }
    // two slashes are for something to say that begins with one
    if (line[0] == '/' && line[1] != '/')
        command(line + 1);
    else
        say(current, line + (line[0] == '/'), 0);
}

static void insert(const char *text, size_t n)
{
    if (typed_length + n > TYPED)
        return;
    memmove(typed + typed_at + n, typed + typed_at, typed_length - typed_at + 1);
    memcpy(typed + typed_at, text, n);
    typed_at += n;
    typed_length += n;
}

// Takes out what is between two places, and leaves the cursor there.
static void cut(size_t from, size_t to)
{
    memmove(typed + from, typed + to, typed_length - to + 1);
    typed_length -= to - from;
    typed_at = from;
}

static size_t left_of(size_t at)
{
    while (at && ((unsigned char)typed[--at] & 0xc0) == 0x80)
        ;
    return at;
}

static size_t right_of(size_t at)
{
    while (at < typed_length && ((unsigned char)typed[++at] & 0xc0) == 0x80)
        ;
    return at;
}

// Completes the nickname before the cursor from those who have spoken here, the latest first;
// pressed again, with the one before that.
static void complete(int again)
{
    static size_t start, from;
    static char prefix[NAME], last[NAME];
    size_t n;

    if (!again) {
        start = typed_at;
        while (start && typed[start - 1] != ' ')
            start--;
        n = typed_at - start;
        if (!n || n >= sizeof prefix)
            return;
        memcpy(prefix, typed + start, n);
        prefix[n] = 0;
        last[0] = 0;
        from = kept_length;
    }
    // lines may have gone since
    if (from > kept_length || !prefix[0])
        return;
    n = strlen(prefix);
    while (from) {
        struct record r;
        const char *who;

        from = before(from);
        r = record_at(from);
        who = kept + from + sizeof r;
        if (r.window != current || !is_speech(&r) || strncasecmp(who, prefix, n) || !strcasecmp(who, last))
            continue;
        snprintf(last, sizeof last, "%s", who);
        cut(start, typed_at);
        insert(last, strlen(last));
        insert(start ? " " : ": ", start ? 1 : 2);
        return;
    }
}

static void scroll(int by)
{
    struct window *w = &windows[current];

    w->back += by;
    if (w->back < 0)
        w->back = 0;
    draw_lines();
    draw_bar();
}

static void recall_line(int by)
{
    int to = recall_at + by;

    if (to < 0 || to > recall_count)
        return;
    recall_at = to;
    set_typed(to ? recall[to - 1] : "");
}

enum key { UP = 256, DOWN, LEFT, RIGHT, HOME, END, PAGE_UP, PAGE_DOWN, DEL, HELP, ALT };

static void press(int key)
{
    static int last_key;
    int page = rows > 6 ? rows - 5 : 1;
    size_t at;

    switch (key) {
    case '\r': case '\n': enter(); break;
    case 'N' & 31: step_window(1); break;
    case 'P' & 31: step_window(-1); break;
    case UP: recall_line(1); break;
    case DOWN: recall_line(-1); break;
    case PAGE_UP: scroll(page); break;
    case PAGE_DOWN: scroll(-page); break;
    case 'B' & 31: case LEFT: typed_at = left_of(typed_at); break;
    case 'F' & 31: case RIGHT: typed_at = right_of(typed_at); break;
    case 'A' & 31: case HOME: typed_at = 0; break;
    case 'E' & 31: case END: typed_at = typed_length; break;
    case 'H' & 31: case 127: cut(left_of(typed_at), typed_at); break;
    case 'D' & 31: case DEL: cut(typed_at, right_of(typed_at)); break;
    case 'K' & 31: cut(typed_at, typed_length); break;
    case 'U' & 31: cut(0, typed_at); break;
    case 'W' & 31:
        at = typed_at;
        while (at && typed[at - 1] == ' ')
            at--;
        while (at && typed[at - 1] != ' ')
            at--;
        cut(at, typed_at);
        break;
    case 'L' & 31: draw_all(); break;
    case 'C' & 31:
        if (!typed_length)
            tell(current, INFO, "/quit leaves");
        set_typed("");
        break;
    case '\t': complete(last_key == '\t'); break;
    case HELP: strcpy(typed, ""); typed_length = typed_at = 0; command((char[]){ "help" }); break;
    default:
        if (key >= ALT + '1' && key <= ALT + '9' && windows[key - ALT - '1'].used)
            show(key - ALT - '1');
        break;
    }
    last_key = key;
}

// Takes what is typed a byte at a time, and puts together the keys that send several.
static void take(unsigned char c)
{
    static enum { PLAIN, ESCAPE, CONTROL, FUNCTION, CONSOLE } state;
    static int number;
    static char bytes[5];
    static size_t have;

    switch (state) {
    case ESCAPE:
        number = 0;
        state = c == '[' ? CONTROL : c == 'O' ? FUNCTION : PLAIN;
        if (state == PLAIN)
            press(ALT + c);
        return;
    case CONTROL:
        if (c == '[') {
            state = CONSOLE;
            return;
        }
        if (isdigit(c)) {
            number = number < 100 ? number * 10 + c - '0' : number;
            return;
        }
        if (c < 0x40)
            return;
        // fall through
    case FUNCTION:
        state = PLAIN;
        switch (c) {
        case 'A': press(UP); break;
        case 'B': press(DOWN); break;
        case 'C': press(RIGHT); break;
        case 'D': press(LEFT); break;
        case 'H': press(HOME); break;
        case 'F': press(END); break;
        case 'P': press(HELP); break;
        case '~':
            switch (number) {
            case 1: case 7: press(HOME); break;
            case 3: press(DEL); break;
            case 4: case 8: press(END); break;
            case 5: press(PAGE_UP); break;
            case 6: press(PAGE_DOWN); break;
            case 11: press(HELP); break;
            }
        }
        return;
    case CONSOLE:
        // the Linux console's F1 to F5
        state = PLAIN;
        if (c == 'A')
            press(HELP);
        return;
    case PLAIN:
        break;
    }
    if (c == 27) {
        state = ESCAPE;
        have = 0;
    } else if (c < 32 || c == 127) {
        have = 0;
        press(c);
    } else {
        // a character goes in once all of it is there
        if (c < 0x80 || (c & 0xc0) == 0xc0)
            have = 0;
        bytes[have++] = (char)c;
        bytes[have] = 0;
        if (character(bytes)) {
            insert(bytes, have);
            have = 0;
            press(0);
        } else if (have == 4) {
            have = 0;
        }
    }
}

// ----

static void on_signal(int sig)
{
    if (sig == SIGWINCH)
        resized = 1;
    else if (sig != SIGPIPE)
        stop = 1;
}

static void restore(void)
{
    if (!modes_saved)
        return;
    printf("\033[m\033[r\033[2J\033[H");
    fflush(stdout);
    tcsetattr(0, TCSAFLUSH, &saved_modes);
}

static int usage(void)
{
    fprintf(stderr, "usage: irc [-kp] [-n NICK] SERVER[:PORT] [CHANNEL...]\n");
    return 2;
}

static int is_nick(const char *name)
{
    return *name && strlen(name) < NAME - 8 && !isdigit((unsigned char)*name) && *name != '-' && !is_channel(name) &&
           !name[strcspn(name, " \t\r\n:@!,*?")];
}

static int ask_nick(void)
{
    const char *name = getenv("IRCNICK");
    char line[128];

    if (name && is_nick(name)) {
        strcpy(nick, name);
        return 0;
    }
    for (;;) {
        fputs("Nickname: ", stdout);
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin))
            return -1;
        line[strcspn(line, "\r\n")] = 0;
        if (is_nick(line)) {
            strcpy(nick, line);
            return 0;
        }
        puts("A nickname is one word of letters and digits that begins with a letter.");
    }
}

int main(int argc, char **argv)
{
    static const int signals[] = { SIGWINCH, SIGTERM, SIGHUP, SIGINT, SIGPIPE };
    struct sigaction action = { .sa_handler = on_signal };
    struct termios raw;
    char *colon;
    int opt;

    while ((opt = getopt(argc, argv, "kpn:")) != -1) {
        switch (opt) {
        case 'k':
            unchecked = 1;
            break;
        case 'p':
            plain = 1;
            break;
        case 'n':
            if (!is_nick(optarg)) {
                fprintf(stderr, "irc: %s cannot be a nickname\n", optarg);
                return 2;
            }
            strcpy(nick, optarg);
            break;
        default:
            return usage();
        }
    }
    if (optind == argc)
        return usage();
    host = argv[optind];
    first_channels = argv + optind + 1;
    port = plain ? "6667" : "6697";
    colon = strchr(argv[optind], ':');
    if (colon) {
        *colon = 0;
        port = colon + 1;
    }
    if (!isatty(0) || !isatty(1) || tcgetattr(0, &saved_modes) < 0) {
        fprintf(stderr, "irc: this is not a terminal\n");
        return 1;
    }
    if (!nick[0] && ask_nick() < 0)
        return 1;

    // As much as there is up to 256 KB, with some left over for the C library and the stack.
    for (kept_size = 256 * 1024; kept_size >= 8 * 1024; kept_size /= 2) {
        kept = malloc(kept_size + 8 * 1024);
        if (kept) {
            free(kept);
            kept = malloc(kept_size);
            break;
        }
    }
    if (!kept) {
        fprintf(stderr, "irc: %s\n", strerror(ENOMEM));
        return 1;
    }

    // a handler, even one that does nothing, is not passed on to tls and nc as ignoring would be
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; i++)
        sigaction(signals[i], &action, NULL);
    raw = saved_modes;
    raw.c_iflag &= ~(tcflag_t)(ICRNL | IXON | INLCR | IGNCR);
    raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    modes_saved = 1;
    atexit(restore);
    tcsetattr(0, TCSAFLUSH, &raw);
    setvbuf(stdout, NULL, _IOFBF, 2048);

    windows[SERVER].used = 1;
    measure();
    fputs("\033[m\033[2J", stdout);
    draw_all();
    dial();
    while (!stop) {
        struct pollfd p[2] = { { .fd = 0, .events = POLLIN }, { .fd = link_from, .events = POLLIN } };
        time_t now;
        int ready;

        if (resized) {
            resized = 0;
            measure();
            fputs("\033[2J", stdout);
            draw_all();
        }
        draw_typed();
        fflush(stdout);
        ready = poll(p, 2, quit_at || retry_at ? 500 : 10000);
        if (ready > 0 && p[0].revents) {
            unsigned char keys[64];
            ssize_t n = read(0, keys, sizeof keys);

            if (n == 0 || (n < 0 && errno != EINTR))
                break;
            for (ssize_t i = 0; i < n; i++)
                take(keys[i]);
        }
        // what was typed may have ended the connection, or begun another
        if (ready > 0 && p[1].revents && p[1].fd == link_from)
            receive();
        now = time(NULL);
        if (quit_at && now >= quit_at)
            break;
        if (retry_at && now >= retry_at)
            dial();
        if (link_pid && now - heard > 240) {
            lost("The server does not answer");
        } else if (registered && now - heard > 120 && !pinged) {
            transmit("PING :%s", host);
            pinged = 1;
        }
    }
    hang_up();
    return 0;
}
