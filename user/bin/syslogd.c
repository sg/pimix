// syslogd: writes the kernel's messages and those of programs to files in /var/log, on a card that
// is Pimix's and nowhere else.
//
//   kernel      what dmesg shows
//   auth        logins and refused passwords, from programs that act as root; root reads it
//   messages    everything else
//
// Messages are gathered and written together, so that the card is not kept busy. No file is open
// in between, as the card could not then be unmounted.

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "card.h"

#define CARD_AT "/mnt/sd"
#define LOGS    "/var/log"
#define LARGEST (256 * 1024)
#define PENDING 2048
#define LINE    256

// in seconds: how long a message may wait to be written, and one that is an error or the kernel's
#define GATHER        30
#define GATHER_URGENT 1
// Errors are not written more often than this: on a card that is failing, writing one makes the next.
#define URGENT_APART  10
// in milliseconds: when the system is stopping, how long to go on while programs still log
#define QUIET    300
#define LONGEST  2000

enum { KERNEL, MESSAGES, AUTH, FILES };

static const struct {
    const char *path;
    mode_t mode;
} files[FILES] = { { LOGS "/kernel", 0644 }, { LOGS "/messages", 0644 }, { LOGS "/auth", 0600 } };

// lines that have not been written, each with the number of its file in front
static char pending[PENDING];
static size_t used;
static unsigned lost;
static int urgent;
static long long first_at, written_at = -URGENT_APART * 1000;

static int log_fd;
static volatile sig_atomic_t stopping, asked;

static long long now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

// An empty message ends the wait in poll() even if the signal comes just before it.
static void on_signal(int sig)
{
    int err = errno;

    if (sig == SIGHUP)
        asked = 1;
    else
        stopping = 1;
    write(log_fd, "\n", 1);
    errno = err;
}

static int card_is_there(void)
{
    struct stat card, logs;

    if (access(CARD_AT CARD_MARK, F_OK) < 0 || stat(CARD_AT, &card) < 0)
        return 0;
    if (stat(LOGS, &logs) < 0) {
        if (stat("/var", &logs) < 0 || logs.st_dev != card.st_dev || mkdir(LOGS, 0755) < 0)
            return 0;
        return 1;
    }
    return logs.st_dev == card.st_dev;
}

static int write_file(int which, size_t size)
{
    const char *path = files[which].path;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, files[which].mode), err = 0;
    struct stat st;

    if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size + (off_t)size > LARGEST) {
        char old[32];

        close(fd);
        snprintf(old, sizeof old, "%s.old", path);
        rename(path, old);
        fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, files[which].mode);
    }
    if (fd < 0)
        return -1;
    for (char *line = pending, *end; line < pending + used && !err; line = end) {
        end = memchr(line, '\n', (size_t)(pending + used - line));
        end++;
        if (line[0] == which && write(fd, line + 1, (size_t)(end - line - 1)) != end - line - 1)
            err = -1;
    }
    if (!err && urgent)
        err = fsync(fd);
    close(fd);
    return err;
}

static void flush(void)
{
    size_t size[FILES] = { 0 };
    unsigned count[FILES] = { 0 };

    if (!used || !card_is_there())
        return;
    for (char *line = pending, *end; line < pending + used; line = end) {
        end = memchr(line, '\n', (size_t)(pending + used - line));
        end++;
        size[(int)line[0]] += (size_t)(end - line - 1);
        count[(int)line[0]]++;
    }
    for (int i = 0; i < FILES; i++) {
        if (count[i] && write_file(i, size[i]) < 0)
            lost += count[i];
    }
    used = 0;
    urgent = 0;
    written_at = now_ms();
}

static void add(int which, int is_urgent, const char *text)
{
    char stamp[24];
    time_t t = time(NULL);
    const struct tm *tm = localtime(&t);
    size_t len = strlen(text), stamped;

    stamped = (size_t)snprintf(stamp, sizeof stamp, "%04d-%02d-%02d %02d:%02d:%02d ", tm->tm_year + 1900, tm->tm_mon + 1,
                               tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec);
    if (used + 1 + stamped + len + 1 > PENDING)
        flush();
    if (used + 1 + stamped + len + 1 > PENDING) {
        // the card is not there: the oldest messages say most about why
        lost++;
        return;
    }
    if (!used)
        first_at = now_ms();
    pending[used++] = (char)which;
    memcpy(pending + used, stamp, stamped);
    memcpy(pending + used + stamped, text, len);
    used += stamped + len;
    pending[used++] = '\n';
    urgent |= is_urgent;
}

// Characters that would do something to the terminal the file is shown on are not kept, nor is the
// end of a line inside a message, with which a stranger could make what follows look like another.
static void make_plain(char *text)
{
    for (; *text; text++) {
        unsigned char c = (unsigned char)*text;

        if (c == '\t')
            *text = ' ';
        else if (c < ' ' || c == 0x7f)
            *text = '?';
    }
}

// Takes one message: "USER <PRIORITY>TEXT", where the kernel has put USER there and the program
// the rest.
static void from_program(char *message)
{
    char *text;
    long user = strtol(message, &text, 10), priority = LOG_USER | LOG_NOTICE;

    if (*text == ' ')
        text++;
    if (*text == '<') {
        char *end;
        long given = strtol(text + 1, &end, 10);

        if (end > text + 1 && *end == '>' && given >= 0 && given <= (LOG_FACMASK | LOG_PRIMASK)) {
            priority = given;
            text = end + 1;
        }
    }

    int facility = (int)priority & LOG_FACMASK;
    // anyone can write to /dev/log, and must not be able to make up a login
    int which = user == 0 && (facility == LOG_AUTH || facility == LOG_AUTHPRIV) ? AUTH : MESSAGES;

    for (size_t len = strlen(text); len && text[len - 1] == '\n'; len--)
        text[len - 1] = 0;
    make_plain(text);
    if (text[0])
        add(which, LOG_PRI(priority) <= LOG_ERR, text);
}

// The kernel's messages come as they are printed, a line often in several pieces.
static void from_kernel(int fd)
{
    static char line[LINE];
    static size_t len;
    char piece[64];
    ssize_t n;

    while ((n = read(fd, piece, sizeof piece)) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (piece[i] != '\n')
                line[len++] = piece[i];
            if (piece[i] == '\n' || len == sizeof line - 1) {
                line[len] = 0;
                make_plain(line);
                if (len)
                    add(KERNEL, 1, line);
                len = 0;
            }
        }
    }
}

static long long write_at(void)
{
    long long at = first_at + GATHER * 1000;

    if (urgent) {
        long long soon = first_at + GATHER_URGENT * 1000, apart = written_at + URGENT_APART * 1000;

        if (soon < apart)
            soon = apart;
        if (soon < at)
            at = soon;
    }
    return at;
}

int main(int argc, char **argv)
{
    static char message[LINE + 1];
    struct sigaction action = { .sa_handler = on_signal };
    struct pollfd fds[2] = { { .events = POLLIN }, { .events = POLLIN } };
    long long stop_at = 0;

    (void)argv;
    if (argc > 1) {
        fprintf(stderr, "usage: syslogd      writes what the kernel and programs report to " LOGS "\n");
        return 2;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "syslogd: only root can collect the system's messages\n");
        return 1;
    }
    log_fd = fds[0].fd = open("/dev/log", O_RDWR | O_CLOEXEC);
    if (log_fd < 0) {
        if (errno == EBUSY)
            fprintf(stderr, "syslogd: it is running already\n");
        else
            perror("syslogd: /dev/log");
        return 1;
    }
    fds[1].fd = open("/dev/kmsg", O_RDONLY | O_CLOEXEC);
    if (fds[1].fd < 0) {
        perror("syslogd: /dev/kmsg");
        return 1;
    }
    umask(0);
    chdir("/");
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);

    for (;;) {
        long long now = now_ms(), wait = -1;
        ssize_t n;

        if (stopping) {
            if (!stop_at)
                stop_at = now + LONGEST;
            wait = stop_at - now < QUIET ? stop_at - now : QUIET;
            if (wait <= 0)
                break;
        } else if (used) {
            wait = write_at() - now;
            if (wait <= 0) {
                flush();
                // it may be a while before the card is there
                if (used)
                    first_at = now, urgent = 0;
                continue;
            }
        }

        // what has been asked for is written once there is nothing left to read
        int ready = poll(fds, 2, asked ? 0 : (int)wait);

        if (ready == 0 && asked) {
            asked = 0;
            flush();
            continue;
        }
        if (ready == 0 && stopping)
            break;
        if (ready <= 0)
            continue;
        if (fds[1].revents)
            from_kernel(fds[1].fd);
        if (fds[0].revents && (n = read(log_fd, message, sizeof message - 1)) > 0) {
            message[n] = 0;
            from_program(message);
        }
        if (lost && used < PENDING / 2 && card_is_there()) {
            char note[48];

            snprintf(note, sizeof note, "syslogd: %u messages were lost", lost);
            lost = 0;
            add(MESSAGES, 0, note);
        }
    }
    flush();
    return 0;
}
