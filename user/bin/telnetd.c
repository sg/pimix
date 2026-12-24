// telnetd: gives whoever connects a terminal of their own, on which login asks who they are.
//
// Everything typed, passwords included, crosses the network as it is, so it is for a network
// on which nobody is listening who should not.

#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <syslog.h>

#include "netutil.h"

#define SESSIONS 4
#define LOGIN    "/bin/login"

// The bytes of the protocol that are not what was typed.
enum { SE = 240, SB = 250, WILL = 251, WONT = 252, DO = 253, DONT = 254, IAC = 255 };
enum { OPT_ECHO = 1, OPT_SGA = 3, OPT_TTYPE = 24, OPT_NAWS = 31 };

// Where the bytes that arrive are in the protocol.
enum state { DATA, AFTER_CR, AFTER_IAC, AFTER_VERB, IN_SUB, IN_SUB_IAC };

struct session {
    int sock;
    int master;
    pid_t shell;
    enum state state;
    uint8_t verb;
    // an option's own message, such as the size of the other end's window
    uint8_t sub[16];
    unsigned sub_size;
    // what has been read from one side and not yet written to the other
    uint8_t to_sock[1024];
    size_t to_sock_size;
    uint8_t to_shell[256];
    size_t to_shell_size;
};

static struct session sessions[SESSIONS];
extern char **environ;

static void end(struct session *s)
{
    // closing its terminal's other end is what tells the shell
    close(s->master);
    close(s->sock);
    s->sock = -1;
}

// Queues bytes for the other end as they are, protocol and all; too many are dropped, which
// only an answer to an option can be.
static void protocol(struct session *s, const uint8_t *bytes, size_t n)
{
    if (s->to_sock_size + n <= sizeof s->to_sock) {
        memcpy(s->to_sock + s->to_sock_size, bytes, n);
        s->to_sock_size += n;
    }
}

static void option(struct session *s, uint8_t verb, uint8_t opt)
{
    // offers are answered only when refused: agreeing again to what was agreed at the start
    // would have the two ends answering each other for ever
    if (verb == DO && opt != OPT_ECHO && opt != OPT_SGA)
        protocol(s, (uint8_t[]){ IAC, WONT, opt }, 3);
    else if (verb == WILL && opt != OPT_NAWS && opt != OPT_SGA)
        protocol(s, (uint8_t[]){ IAC, DONT, opt }, 3);
}

static void sub_option(struct session *s)
{
    if (s->sub_size == 5 && s->sub[0] == OPT_NAWS) {
        struct winsize size = { .ws_col = (unsigned short)(s->sub[1] << 8 | s->sub[2]),
                                .ws_row = (unsigned short)(s->sub[3] << 8 | s->sub[4]) };

        if (size.ws_col && size.ws_row)
            ioctl(s->master, TIOCSWINSZ, &size);
    }
}

// Takes what came from the network apart: what was typed goes to the shell's terminal.
static void from_network(struct session *s, const uint8_t *in, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t c = in[i];

        switch (s->state) {
        case AFTER_CR:
            s->state = DATA;
            // the Enter key arrives as a carriage return and one of these, which says nothing
            if (c == 0 || c == '\n')
                break;
            // fall through
        case DATA:
            if (c == IAC) {
                s->state = AFTER_IAC;
            } else {
                s->to_shell[s->to_shell_size++] = c;
                if (c == '\r')
                    s->state = AFTER_CR;
            }
            break;
        case AFTER_IAC:
            if (c == IAC) {
                s->to_shell[s->to_shell_size++] = c;
                s->state = DATA;
            } else if (c >= WILL) {
                s->verb = c;
                s->state = AFTER_VERB;
            } else if (c == SB) {
                s->sub_size = 0;
                s->state = IN_SUB;
            } else {
                s->state = DATA;
            }
            break;
        case AFTER_VERB:
            option(s, s->verb, c);
            s->state = DATA;
            break;
        case IN_SUB:
            if (c == IAC)
                s->state = IN_SUB_IAC;
            else if (s->sub_size < sizeof s->sub)
                s->sub[s->sub_size++] = c;
            break;
        case IN_SUB_IAC:
            if (c == SE) {
                sub_option(s);
                s->state = DATA;
            } else {
                if (s->sub_size < sizeof s->sub)
                    s->sub[s->sub_size++] = c;
                s->state = IN_SUB;
            }
            break;
        }
    }
}

// Writes what it can of a buffer without waiting; -1 if the other side has gone.
static int drain(int fd, uint8_t *buf, size_t *size)
{
    ssize_t n = *size ? write(fd, buf, *size) : 0;

    if (n < 0)
        return errno == EAGAIN || errno == EINTR ? 0 : -1;
    memmove(buf, buf + n, *size - (size_t)n);
    *size -= (size_t)n;
    return 0;
}

static void begin(int sock)
{
    static const uint8_t offers[] = { IAC, WILL, OPT_ECHO, IAC, WILL, OPT_SGA, IAC, DO, OPT_SGA, IAC, DO, OPT_NAWS };
    struct session *s = NULL;
    char terminal[16];
    int slave = -1;

    for (int i = 0; i < SESSIONS && !s; i++) {
        if (sessions[i].sock < 0)
            s = &sessions[i];
    }
    if (!s || openpty(&s->master, &slave, terminal, NULL, NULL) < 0) {
        static const char full[] = "telnetd: no terminal is free\r\n";

        syslog(LOG_WARNING, "no terminal is free for a connection from %s", net_peer(sock));
        write(sock, full, sizeof full - 1);
        close(sock);
        return;
    }

    // the shell is to have the terminal and nothing else of what is open here: while it had
    // the other end too, closing that end here would not hang the terminal up
    fcntl(s->master, F_SETFD, FD_CLOEXEC);
    fcntl(slave, F_SETFD, FD_CLOEXEC);

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    // -r has login refuse an account that has no password
    char *argv[] = { "login", "-r", NULL };
    char *environment[] = { "PATH=/bin:/usr/bin", "TERM=vt100", NULL };
    int err;

    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attr);
    // opened by the shell itself, as the leader of a new session, the terminal becomes the
    // one its keys send signals to
    posix_spawn_file_actions_addopen(&actions, 0, terminal, O_RDWR, 0);
    posix_spawn_file_actions_adddup2(&actions, 0, 1);
    posix_spawn_file_actions_adddup2(&actions, 0, 2);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
    err = posix_spawn(&s->shell, LOGIN, &actions, &attr, argv, environment);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(slave);
    if (err) {
        syslog(LOG_ERR, "no room for a connection from %s: %s", net_peer(sock), strerror(err));
        close(s->master);
        close(sock);
        return;
    }
    // login says who logged in on the terminal, and only this knows from where; root's log has both
    syslog(LOG_AUTH | LOG_INFO, "%s is a connection from %s", terminal + 5, net_peer(sock));
    fcntl(s->master, F_SETFL, O_RDWR | O_NONBLOCK);
    fcntl(sock, F_SETFL, O_RDWR | O_NONBLOCK);
    s->sock = sock;
    s->state = DATA;
    s->to_sock_size = s->to_shell_size = 0;
    protocol(s, offers, sizeof offers);
}

static void serve(struct session *s, short sock_events, short master_events)
{
    uint8_t buf[256];
    ssize_t n;

    if ((sock_events & (POLLIN | POLLHUP | POLLERR)) && s->to_shell_size == 0) {
        n = read(s->sock, buf, sizeof s->to_shell);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            end(s);
            return;
        }
        if (n > 0)
            from_network(s, buf, (size_t)n);
    }
    // a byte may double on its way out, so half the room is what can be read for it
    if ((master_events & (POLLIN | POLLHUP)) && s->to_sock_size <= sizeof s->to_sock / 2) {
        n = read(s->master, buf, sizeof buf);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            end(s);
            return;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == IAC)
                s->to_sock[s->to_sock_size++] = IAC;
            s->to_sock[s->to_sock_size++] = buf[i];
        }
    }
    if (drain(s->sock, s->to_sock, &s->to_sock_size) < 0 || drain(s->master, s->to_shell, &s->to_shell_size) < 0)
        end(s);
}

int main(int argc, char **argv)
{
    const char *port = argc == 2 ? argv[1] : "23";
    int listener;

    if (argc > 2) {
        fprintf(stderr, "usage: telnetd [PORT]\n");
        return 2;
    }
    listener = net_listen("telnetd", port);
    if (listener < 0)
        return 1;
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < SESSIONS; i++)
        sessions[i].sock = -1;
    openlog("telnetd", 0, LOG_DAEMON);
    syslog(LOG_INFO, "waiting on port %s", port);

    for (;;) {
        struct pollfd fds[1 + 2 * SESSIONS] = { { .fd = listener, .events = POLLIN } };

        for (int i = 0; i < SESSIONS; i++) {
            struct session *s = &sessions[i];
            struct pollfd *sock = &fds[1 + 2 * i], *master = sock + 1;

            sock->fd = master->fd = -1;
            if (s->sock < 0)
                continue;
            sock->fd = s->sock;
            master->fd = s->master;
            // each side is read only when there is room for what it gives, and asked
            // about writing only when something waits to be written
            sock->events = (short)((s->to_shell_size ? 0 : POLLIN) | (s->to_sock_size ? POLLOUT : 0));
            master->events = (short)((s->to_sock_size <= sizeof s->to_sock / 2 ? POLLIN : 0) |
                                     (s->to_shell_size ? POLLOUT : 0));
        }
        // the wait ends every second so that shells that have ended are collected
        if (poll(fds, 1 + 2 * SESSIONS, 1000) < 0 && errno != EINTR) {
            perror("telnetd: poll");
            return 1;
        }
        while (waitpid(-1, NULL, WNOHANG) > 0)
            ;
        for (int i = 0; i < SESSIONS; i++) {
            if (sessions[i].sock >= 0 && (fds[1 + 2 * i].revents || fds[2 + 2 * i].revents))
                serve(&sessions[i], fds[1 + 2 * i].revents, fds[2 + 2 * i].revents);
        }
        if (fds[0].revents & POLLIN) {
            int sock = accept4(listener, NULL, NULL, SOCK_CLOEXEC);

            if (sock >= 0)
                begin(sock);
        }
    }
}
