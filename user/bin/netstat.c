// netstat: lists the network's connections, and the ports that programs wait on.
//
//   netstat [-atulen]
//
//   -a   everything: what -l lists and the connections
//   -l   only the ports waited on: TCP ports listening, and UDP ports not connected to one place
//   -t   only TCP          -u   only UDP
//   -e   the user each belongs to
//   -n   numbers for addresses and ports, which is all this netstat gives anyway
//
// With neither -a nor -l it lists the connections, as other systems' netstat does. Recv-Q is
// what has arrived and no program has taken, and Send-Q what has been sent and not yet
// acknowledged; both columns are left out when they would make a line wider than the terminal.

#include <pwd.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define MAX_LINES 64

// Linux's numbers for the states of a TCP connection, which /proc/net/tcp gives
static const char *const states[] = {
    "",          "ESTABLISHED", "SYN_SENT", "SYN_RECV",   "FIN_WAIT1", "FIN_WAIT2",
    "TIME_WAIT", "CLOSE",       "CLOSE_WAIT", "LAST_ACK", "LISTEN",    "CLOSING",
};
#define LISTEN 10
#define CLOSE  7

struct line {
    const char *proto;
    char local[28], remote[28], user[12];
    unsigned send_q, receive_q;
    const char *state;
};

static struct line lines[MAX_LINES];
static int count;
static int all, listening, user;

// The address is as the kernel holds it, its first byte on the network the lowest.
static void address(char *out, size_t n, unsigned long a, unsigned port)
{
    char p[12] = "*";

    if (port)
        snprintf(p, sizeof p, "%u", port & 0xffff);
    snprintf(out, n, "%lu.%lu.%lu.%lu:%s", a & 255, a >> 8 & 255, a >> 16 & 255, a >> 24 & 255, p);
}

static int read_table(const char *proto)
{
    char path[32], text[160];
    FILE *in;

    snprintf(path, sizeof path, "/proc/net/%s", proto);
    in = fopen(path, "r");
    if (!in || !fgets(text, sizeof text, in)) {
        perror(path);
        if (in)
            fclose(in);
        return 1;
    }
    while (fgets(text, sizeof text, in) && count < MAX_LINES) {
        unsigned long local, remote, uid;
        unsigned local_port, remote_port, state, send_q, receive_q;

        if (sscanf(text, "%*u: %lx:%x %lx:%x %x %x:%x %*s %*s %lu", &local, &local_port, &remote, &remote_port, &state,
                   &send_q, &receive_q, &uid) != 8)
            continue;

        // a UDP port that is not connected is one a program waits on for anyone's datagrams
        int waits = proto[0] == 't' ? state == LISTEN : state == CLOSE;

        if (waits ? !(all || listening) : listening)
            continue;

        struct line *l = &lines[count++];
        const struct passwd *pw = user ? getpwuid((uid_t)uid) : NULL;

        l->proto = proto;
        address(l->local, sizeof l->local, local, local_port);
        address(l->remote, sizeof l->remote, remote, remote_port);
        l->send_q = send_q;
        l->receive_q = receive_q;
        l->state = proto[0] == 'u' ? (state == CLOSE ? "" : "ESTABLISHED") : state < 12 ? states[state] : "?";
        if (pw)
            snprintf(l->user, sizeof l->user, "%s", pw->pw_name);
        else
            snprintf(l->user, sizeof l->user, "%lu", uid);
    }
    fclose(in);
    return 0;
}

// The width of a column: its heading's, or its longest entry's if that is longer.
static int widest(const char *heading, size_t offset, int text)
{
    int w = (int)strlen(heading);

    for (int i = 0; i < count; i++) {
        const char *at = (const char *)&lines[i] + offset;
        int len = (int)strlen(text ? at : *(const char *const *)at);

        if (len > w)
            w = len;
    }
    return w;
}

int main(int argc, char *argv[])
{
    int tcp = 0, udp = 0, status = 0, c;
    struct winsize size = { .ws_col = 80 };

    while ((c = getopt(argc, argv, "atulen")) != -1) {
        switch (c) {
        case 'a': all = 1; break;
        case 't': tcp = 1; break;
        case 'u': udp = 1; break;
        case 'l': listening = 1; break;
        case 'e': user = 1; break;
        case 'n': break;
        default:
            fprintf(stderr, "usage: netstat [-atulen]\n");
            return 2;
        }
    }
    if (!tcp && !udp)
        tcp = udp = 1;
    if (tcp)
        status |= read_table("tcp");
    if (udp)
        status |= read_table("udp");

    int local = widest("Local Address", offsetof(struct line, local), 1);
    int remote = widest("Foreign Address", offsetof(struct line, remote), 1);
    int state = widest("State", offsetof(struct line, state), 0);
    int width = 5 + 1 + local + 1 + remote + 1 + state + (user ? 1 + widest("User", offsetof(struct line, user), 1) : 0);

    // what is sent elsewhere than a terminal has the queues, as it has no width to keep to
    if (isatty(1))
        ioctl(1, TIOCGWINSZ, &size);
    else
        size.ws_col = 0xffff;
    int queues = width + 14 <= size.ws_col;

    printf("Proto %s%-*s %-*s ", queues ? "Recv-Q Send-Q " : "", local, "Local Address", remote, "Foreign Address");
    if (user)
        printf("%-*s User\n", state, "State");
    else
        printf("State\n");
    for (int i = 0; i < count; i++) {
        const struct line *l = &lines[i];

        printf("%-5s ", l->proto);
        if (queues)
            printf("%6u %6u ", l->receive_q, l->send_q);
        printf("%-*s %-*s ", local, l->local, remote, l->remote);
        if (user)
            printf("%-*s %s\n", state, l->state, l->user);
        else
            printf("%s\n", l->state);
    }
    return status;
}
