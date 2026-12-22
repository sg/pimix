// stty: shows or changes the settings of the terminal on its standard input.
//
//   stty [-a]            the settings
//   stty size            the rows and columns
//   stty SETTING...      echo, -echo and the like; sane, raw, cooked; a control character,
//                        as in "intr ^C" or "erase ^?"; min N, time N, rows N, cols N; a
//                        number alone is the speed in bits a second
//
// For another terminal than the one stty was typed at, give it as the input:
// stty 9600 < /dev/ttyS1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

enum { INPUT, OUTPUT, LOCAL };

static const struct {
    const char *name;
    int where;
    tcflag_t bit;
} flags[] = {
    { "icrnl", INPUT, ICRNL },   { "igncr", INPUT, IGNCR },   { "inlcr", INPUT, INLCR },   { "istrip", INPUT, ISTRIP },
    { "ixon", INPUT, IXON },     { "opost", OUTPUT, OPOST },  { "onlcr", OUTPUT, ONLCR },  { "isig", LOCAL, ISIG },
    { "icanon", LOCAL, ICANON }, { "iexten", LOCAL, IEXTEN }, { "echo", LOCAL, ECHO },     { "echoe", LOCAL, ECHOE },
    { "echok", LOCAL, ECHOK },   { "echonl", LOCAL, ECHONL }, { "noflsh", LOCAL, NOFLSH }, { "tostop", LOCAL, TOSTOP },
};

static const struct {
    const char *name;
    int index;
    cc_t sane;
} chars[] = {
    { "intr", VINTR, 0x03 }, { "quit", VQUIT, 0x1c },  { "erase", VERASE, 0x7f }, { "kill", VKILL, 0x15 }, { "eof", VEOF, 0x04 },
    { "eol", VEOL, 0 },      { "start", VSTART, 0x11 }, { "stop", VSTOP, 0x13 },   { "susp", VSUSP, 0x1a },
};

#define COUNT(a) (sizeof(a) / sizeof(a)[0])

static tcflag_t *flag_word(struct termios *t, int where)
{
    return where == INPUT ? &t->c_iflag : where == OUTPUT ? &t->c_oflag : &t->c_lflag;
}

static void show(struct termios *t)
{
    struct winsize size;

    printf("speed %lu baud;", (unsigned long)cfgetospeed(t));
    if (ioctl(0, TIOCGWINSZ, &size) == 0)
        printf(" rows %u; columns %u;", size.ws_row, size.ws_col);
    putchar('\n');
    for (size_t i = 0; i < COUNT(chars); i++) {
        cc_t c = t->c_cc[chars[i].index];

        if (!c)
            printf("%s = <undef>; ", chars[i].name);
        else if (c < 0x20 || c == 0x7f)
            printf("%s = ^%c; ", chars[i].name, c ^ 0x40);
        else
            printf("%s = %c; ", chars[i].name, c);
    }
    printf("min = %u; time = %u;\n", t->c_cc[VMIN], t->c_cc[VTIME]);
    for (size_t i = 0; i < COUNT(flags); i++)
        printf("%s%s%s", *flag_word(t, flags[i].where) & flags[i].bit ? "" : "-", flags[i].name,
               i + 1 == COUNT(flags) ? "\n" : " ");
}

static void sane(struct termios *t)
{
    t->c_iflag = ICRNL | IXON;
    t->c_oflag = OPOST | ONLCR;
    t->c_lflag = ISIG | ICANON | IEXTEN | ECHO | ECHOE | ECHOK;
    for (size_t i = 0; i < COUNT(chars); i++)
        t->c_cc[chars[i].index] = chars[i].sane;
    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;
}

// A control character as it is typed for stty: ^C, ^?, undef, a number or the character itself.
static cc_t control(const char *s)
{
    if (s[0] == '^' && s[1])
        return s[1] == '?' ? 0x7f : (cc_t)(s[1] & 0x1f);
    if (strcmp(s, "undef") == 0 || strcmp(s, "^-") == 0)
        return 0;
    if (s[0] && s[1])
        return (cc_t)strtoul(s, NULL, 0);
    return (cc_t)s[0];
}

int main(int argc, char *argv[])
{
    struct termios t;
    struct winsize size;
    int resize = 0;

    if (tcgetattr(0, &t) < 0) {
        perror("stty: standard input");
        return 1;
    }
    if (argc == 1 || (argc == 2 && strcmp(argv[1], "-a") == 0)) {
        show(&t);
        return 0;
    }
    // a terminal without a size has none to print, and setting rows or cols alone cannot give it one
    int sized = ioctl(0, TIOCGWINSZ, &size) == 0;

    if (argc == 2 && strcmp(argv[1], "size") == 0) {
        if (!sized) {
            perror("stty: size");
            return 1;
        }
        printf("%u %u\n", size.ws_row, size.ws_col);
        return 0;
    }

    for (int i = 1; i < argc; i++) {
        const char *word = argv[i], *name = word[0] == '-' ? word + 1 : word;
        const char *value = i + 1 < argc ? argv[i + 1] : NULL;
        int off = word[0] == '-';
        size_t n;

        for (n = 0; n < COUNT(flags) && strcmp(name, flags[n].name) != 0; n++)
            ;
        if (n < COUNT(flags)) {
            if (off)
                *flag_word(&t, flags[n].where) &= ~flags[n].bit;
            else
                *flag_word(&t, flags[n].where) |= flags[n].bit;
            continue;
        }
        if (strcmp(word, "sane") == 0 || strcmp(word, "cooked") == 0 || strcmp(word, "-raw") == 0) {
            sane(&t);
            continue;
        }
        if (strcmp(word, "raw") == 0) {
            cfmakeraw(&t);
            t.c_cc[VMIN] = 1;
            t.c_cc[VTIME] = 0;
            continue;
        }
        if (word[0] >= '0' && word[0] <= '9' && word[strspn(word, "0123456789")] == 0) {
            cfsetispeed(&t, (speed_t)strtoul(word, NULL, 10));
            cfsetospeed(&t, (speed_t)strtoul(word, NULL, 10));
            continue;
        }
        for (n = 0; n < COUNT(chars) && strcmp(word, chars[n].name) != 0; n++)
            ;
        if (value && n < COUNT(chars)) {
            t.c_cc[chars[n].index] = control(value);
        } else if (value && strcmp(word, "min") == 0) {
            t.c_cc[VMIN] = (cc_t)atoi(value);
        } else if (value && strcmp(word, "time") == 0) {
            t.c_cc[VTIME] = (cc_t)atoi(value);
        } else if (value && sized && strcmp(word, "rows") == 0) {
            size.ws_row = (unsigned short)atoi(value);
            resize = 1;
        } else if (value && sized && (strcmp(word, "cols") == 0 || strcmp(word, "columns") == 0)) {
            size.ws_col = (unsigned short)atoi(value);
            resize = 1;
        } else {
            fprintf(stderr, "stty: %s: not a setting, or the value it takes is missing\n", word);
            return 2;
        }
        i++;
    }
    if (tcsetattr(0, TCSADRAIN, &t) < 0 || (resize && ioctl(0, TIOCSWINSZ, &size) < 0)) {
        perror("stty");
        return 1;
    }
    return 0;
}
