// telnet: a terminal on another machine.

#include <poll.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>

#include "netutil.h"

enum { SE = 240, SB = 250, WILL = 251, WONT = 252, DO = 253, DONT = 254, IAC = 255 };
enum { OPT_ECHO = 1, OPT_SGA = 3, OPT_TTYPE = 24, OPT_NAWS = 31 };
enum state { DATA, AFTER_IAC, AFTER_VERB, IN_SUB, IN_SUB_IAC };

// Ctrl and ]: typed here, it ends the connection.
#define ESCAPE 0x1d

static struct termios was;
static int changed;
static int sock;

static void restore(void)
{
    if (changed)
        tcsetattr(0, TCSANOW, &was);
}

static void send_size(void)
{
    struct winsize size = { .ws_row = 24, .ws_col = 80 };

    ioctl(1, TIOCGWINSZ, &size);
    write_all(sock, (uint8_t[]){ IAC, SB, OPT_NAWS, (uint8_t)(size.ws_col >> 8), (uint8_t)size.ws_col,
                                 (uint8_t)(size.ws_row >> 8), (uint8_t)size.ws_row, IAC, SE }, 9);
}

static void option(uint8_t verb, uint8_t opt)
{
    // each offer is answered once, as it comes, and nothing is offered from here: an end
    // that answered answers would never stop
    if (verb == DO && opt == OPT_NAWS) {
        write_all(sock, (uint8_t[]){ IAC, WILL, opt }, 3);
        send_size();
    } else if (verb == DO) {
        write_all(sock, (uint8_t[]){ IAC, opt == OPT_TTYPE || opt == OPT_SGA ? WILL : WONT, opt }, 3);
    } else if (verb == WILL) {
        write_all(sock, (uint8_t[]){ IAC, opt == OPT_ECHO || opt == OPT_SGA ? DO : DONT, opt }, 3);
    }
}

static void sub_option(const uint8_t *sub, size_t n)
{
    const char *term = getenv("TERM");

    // the other end asks what kind of terminal this is
    if (n >= 2 && sub[0] == OPT_TTYPE && sub[1] == 1) {
        write_all(sock, (uint8_t[]){ IAC, SB, OPT_TTYPE, 0 }, 4);
        write_all(sock, term ? term : "dumb", strlen(term ? term : "dumb"));
        write_all(sock, (uint8_t[]){ IAC, SE }, 2);
    }
}

int main(int argc, char **argv)
{
    static uint8_t in[1024], out[2048], sub[32];
    enum state state = DATA;
    uint8_t verb = 0;
    size_t sub_size = 0;

    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: telnet HOST [PORT]\n");
        return 2;
    }
    sock = net_connect("telnet", argv[1], argc == 3 ? argv[2] : "23");
    if (sock < 0)
        return 1;
    fprintf(stderr, "Connected to %s. Ctrl and ] together end the connection.\n", argv[1]);
    if (tcgetattr(0, &was) == 0) {
        struct termios raw = was;

        // every key goes to the other end as it is typed, which does the echoing
        raw.c_iflag &= ~(tcflag_t)(ICRNL | IXON | ISTRIP);
        raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        changed = tcsetattr(0, TCSANOW, &raw) == 0;
        atexit(restore);
    }

    for (;;) {
        struct pollfd p[2] = { { .fd = sock, .events = POLLIN }, { .fd = 0, .events = POLLIN } };
        ssize_t n;
        size_t used = 0;

        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (p[0].revents) {
            n = read(sock, in, sizeof in);
            if (n <= 0)
                break;
            for (ssize_t i = 0; i < n; i++) {
                uint8_t c = in[i];

                switch (state) {
                case DATA:
                    if (c == IAC)
                        state = AFTER_IAC;
                    else
                        out[used++] = c;
                    break;
                case AFTER_IAC:
                    state = DATA;
                    if (c == IAC) {
                        out[used++] = c;
                    } else if (c >= WILL) {
                        verb = c;
                        state = AFTER_VERB;
                    } else if (c == SB) {
                        sub_size = 0;
                        state = IN_SUB;
                    }
                    break;
                case AFTER_VERB:
                    option(verb, c);
                    state = DATA;
                    break;
                case IN_SUB:
                    if (c == IAC)
                        state = IN_SUB_IAC;
                    else if (sub_size < sizeof sub)
                        sub[sub_size++] = c;
                    break;
                case IN_SUB_IAC:
                    if (c == SE) {
                        sub_option(sub, sub_size);
                        state = DATA;
                    } else {
                        state = IN_SUB;
                    }
                    break;
                }
            }
            write_all(1, out, used);
        }
        if (p[1].revents) {
            n = read(0, in, sizeof in / 2);
            if (n <= 0)
                break;
            used = 0;
            for (ssize_t i = 0; i < n; i++) {
                if (in[i] == ESCAPE) {
                    n = -1;
                    break;
                }
                out[used++] = in[i];
                // these two would otherwise be read as the start of something else
                if (in[i] == IAC)
                    out[used++] = IAC;
                else if (in[i] == '\r')
                    out[used++] = 0;
            }
            if (write_all(sock, out, used) < 0 || n < 0)
                break;
        }
    }
    restore();
    changed = 0;
    fprintf(stderr, "\nConnection closed.\n");
    return 0;
}
