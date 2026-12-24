// The first program. It runs /etc/rc once, then keeps a shell on each terminal listed in
// /etc/ttys for as long as the system is up, and waits for the programs whose parents ended
// before they did. On a terminal marked "wait" the shell is not started until there is someone to
// use it. A signal has it stop the machine, after telling every program to end:
//
//   SIGTERM, SIGINT    start again (Ctrl, Alt and Del together send SIGINT)
//   SIGUSR1            stop, with the power left on
//   SIGUSR2, SIGPWR    switch the power off (the power key sends SIGPWR)
//   SIGQUIT            start again as the USB drive that a new system is copied to

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syslog.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SHELL "/bin/sh"
#define TTYS  "/etc/ttys"
#define LOGIN "/bin/login"
#define CLOCK_FILE "/var/lib/clock"

#define TERMINALS 8
// a shell that ends sooner than the first of these, in seconds, is not started again for
// the second, so that a terminal whose shell cannot run does not take all the processor
#define TOO_SOON   2
#define HOLD_OFF   10
// how long programs are given to end, in tenths of a second, before they are made to
#define GRACE 30

struct terminal {
    char device[5 + 16];
    char term[5 + 16];
    // whoever comes to the terminal is asked who they are, where otherwise they get root's shell
    int asks;
    // the shell waits for the terminal to be shown on the screen, or for Enter there
    int waits;
    // the terminal, open to see that, or -1; and what to look for
    int fd;
    short events;
    pid_t shell;
    time_t started;
    time_t not_before;
};

// What is used when /etc/ttys cannot be read: the serial port and the first screen.
static struct terminal terminals[TERMINALS] = {
    { .device = "/dev/ttyS0", .term = "TERM=vt100" },
    { .device = "/dev/tty0", .term = "TERM=linux" },
};
static int nterminals = 2;

static void say(const char *what, const char *why)
{
    char line[160];
    int len = snprintf(line, sizeof line, "init: %s: %s\n", what, why);

    write(2, line, (size_t)len);
}

static time_t now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec;
}

// Each line gives a terminal's device under /dev, what TERM is to be for its shell, then
// "login" if the terminal is to ask for a name and password, and "wait" if its shell is to be
// started only once someone is there.
static void read_terminals(void)
{
    FILE *f = fopen(TTYS, "r");
    char line[128];
    int n = 0;

    if (!f)
        return;
    while (n < TERMINALS && fgets(line, sizeof line, f)) {
        char *device = strtok(line, " \t\n");
        char *term = device ? strtok(NULL, " \t\n") : NULL;

        if (!device || *device == '#')
            continue;
        memset(&terminals[n], 0, sizeof terminals[n]);
        snprintf(terminals[n].device, sizeof terminals[n].device, "/dev/%s", device);
        snprintf(terminals[n].term, sizeof terminals[n].term, "TERM=%s", term ? term : "dumb");
        for (char *how = term ? strtok(NULL, " \t\n") : NULL; how; how = strtok(NULL, " \t\n")) {
            terminals[n].asks |= !strcmp(how, "login");
            terminals[n].waits |= !strcmp(how, "wait");
        }
        n++;
    }
    fclose(f);
    if (n)
        nterminals = n;
}

// Starts a shell: on a terminal, as one that someone has logged in to, or to run the script
// that argv gives with the console init itself has.
static pid_t start(const char *program, char *const argv[], const struct terminal *on)
{
    char *environment[] = {
        "HOME=/root", "PATH=/bin:/usr/bin", "SHELL=" SHELL, "USER=root", "LOGNAME=root", on ? (char *)on->term : NULL, NULL,
    };
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    pid_t pid = -1;
    int err = posix_spawn_file_actions_init(&actions);

    if (!err) {
        err = posix_spawnattr_init(&attr);
        if (err)
            posix_spawn_file_actions_destroy(&actions);
    }
    if (!err && on) {
        // the terminal may have been left as the last user's
        if (chown(on->device, 0, 0) < 0 || chmod(on->device, 0620) < 0)
            say(on->device, strerror(errno));
        // The shell gets a session of its own, and the first terminal a session's leader
        // opens becomes the session's, which is what makes the interrupt key work there.
        err = posix_spawn_file_actions_addopen(&actions, 0, on->device, O_RDWR, 0);
        if (!err)
            err = posix_spawn_file_actions_adddup2(&actions, 0, 1);
        if (!err)
            err = posix_spawn_file_actions_adddup2(&actions, 0, 2);
        if (!err)
            err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
    }
    if (!err) {
        err = posix_spawn(&pid, program, &actions, &attr, argv, environment);
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
    }
    if (err) {
        say(on ? on->device : program, posix_spawn_strerror_np(err));
        return -1;
    }
    return pid;
}

// Waits until the process has ended, taking note of any others that end meanwhile.
static void wait_for(pid_t pid)
{
    for (;;) {
        pid_t ended = wait(NULL);

        if (ended == pid || (ended < 0 && errno != EINTR))
            return;
    }
}

// Waits for every process to have ended; returns whether they all had in the time given.
static int all_ended(int tenths)
{
    static const struct timespec tenth = { 0, 100000000 };

    for (;;) {
        pid_t ended = waitpid(-1, NULL, WNOHANG);

        if (ended < 0 && errno == ECHILD)
            return 1;
        if (ended > 0)
            continue;
        if (tenths-- <= 0)
            return 0;
        nanosleep(&tenth, NULL);
    }
}

// The PicoCalc has no clock that runs without power. The time is left where /etc/rc finds it
// at the next start, so that the clock then starts from no earlier than now.
static void save_time(void)
{
    FILE *f = fopen(CLOCK_FILE, "w");

    if (f) {
        fprintf(f, "%lld\n", (long long)time(NULL));
        fclose(f);
    }
}

// Run as the handler of the signals that stop the machine, and never returns: nothing init
// was in the middle of matters any more.
static void stop(int sig)
{
    static const char going[] = "\nThe system is going down.\n";
    int how = sig == SIGUSR1                     ? RB_HALT_SYSTEM
              : sig == SIGUSR2 || sig == SIGPWR ? RB_POWER_OFF
              : sig == SIGQUIT                  ? RB_BOOTSEL
                                                : RB_AUTOBOOT;

    write(1, going, sizeof going - 1);
    openlog("init", 0, LOG_DAEMON);
    syslog(LOG_NOTICE, how == RB_AUTOBOOT ? "restarting" : how == RB_BOOTSEL ? "restarting as a USB drive"
                       : how == RB_POWER_OFF ? "switching off" : "stopping");
    // a shell that someone is typing at takes no notice of SIGTERM, but ends when its
    // terminal is said to have gone; a stopped program acts on neither until it continues
    kill(-1, SIGTERM);
    kill(-1, SIGHUP);
    kill(-1, SIGCONT);
    if (!all_ended(GRACE)) {
        kill(-1, SIGKILL);
        all_ended(GRACE);
    }
    save_time();
    sync();
    reboot(how);
    say("reboot", strerror(errno));
    for (;;)
        pause();
}

static void nothing(int sig)
{
    (void)sig;
}

// Has a terminal looked at for someone who wants a shell there. One that is shown gets it at
// once the first time; after a shell has ended, or on the serial port, it takes Enter, and the
// terminal says so.
static void await(struct terminal *term, int ended)
{
    static const char hint[] = "\nPress Enter for a shell.\n";
    char path[sizeof term->device];

    memcpy(path, term->device, sizeof path);
    term->fd = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    if (term->fd < 0) {
        say(term->device, strerror(errno));
        term->waits = 0;
        return;
    }
    term->events = POLLIN | (ended ? 0 : POLLPRI);
    if (ended || strncmp(path, "/dev/ttyS", 9) == 0)
        write(term->fd, hint, sizeof hint - 1);
}

// Waits until there is someone at one of the terminals looked at, or a program has ended.
static void look(void)
{
    struct pollfd fds[TERMINALS];

    for (int i = 0; i < nterminals; i++)
        fds[i] = (struct pollfd){ .fd = terminals[i].waits && !terminals[i].shell ? terminals[i].fd : -1,
                                  .events = terminals[i].events };
    // a program that ends just before this starts to wait does not end the wait, so it is
    // never a long one
    if (poll(fds, (nfds_t)nterminals, 5000) <= 0)
        return;
    for (int i = 0; i < nterminals; i++) {
        if (fds[i].fd < 0 || !fds[i].revents)
            continue;
        tcflush(fds[i].fd, TCIFLUSH);
        close(fds[i].fd);
        terminals[i].fd = -1;
        terminals[i].events = 0;
    }
}

static void catch_signals(void)
{
    static const int stops[] = { SIGTERM, SIGINT, SIGUSR1, SIGUSR2, SIGPWR, SIGQUIT };
    struct sigaction action = { .sa_handler = stop };

    // a second request while the machine is being stopped waits, and so is never acted on
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < sizeof stops / sizeof stops[0]; i++)
        sigaddset(&action.sa_mask, stops[i]);
    // nor do the programs that end meanwhile cut short the time the rest are given
    sigaddset(&action.sa_mask, SIGCHLD);
    for (size_t i = 0; i < sizeof stops / sizeof stops[0]; i++)
        sigaction(stops[i], &action, NULL);

    // these are only there to end a wait: the alarm so that a terminal held back gets its shell
    action.sa_handler = nothing;
    sigaction(SIGALRM, &action, NULL);
    sigaction(SIGCHLD, &action, NULL);
}

int main(void)
{
    catch_signals();
    if (access("/etc/rc", R_OK) == 0) {
        pid_t rc = start(SHELL, (char *[]){ "sh", "/etc/rc", NULL }, NULL);

        if (rc > 0)
            wait_for(rc);
    }
    read_terminals();
    if (chdir("/root") < 0)
        chdir("/");

    for (int i = 0; i < nterminals; i++)
        if (terminals[i].waits)
            await(&terminals[i], 0);

    for (;;) {
        time_t t = now(), next = 0;
        int looking = 0;

        for (int i = 0; i < nterminals; i++) {
            struct terminal *term = &terminals[i];

            if (term->shell > 0)
                continue;
            if (term->waits && term->fd >= 0) {
                looking = 1;
                continue;
            }
            if (t >= term->not_before) {
                // the dash makes it read /etc/profile, as a shell someone has logged in to does
                if (term->asks)
                    term->shell = start(LOGIN, (char *[]){ "login", NULL }, term);
                else
                    term->shell = start(SHELL, (char *[]){ "-sh", NULL }, term);
                term->started = t;
                if (term->shell > 0)
                    continue;
                term->shell = 0;
                term->not_before = t + HOLD_OFF;
            }
            if (!next || term->not_before < next)
                next = term->not_before;
        }
        alarm(next ? (unsigned)(next - t) : 0);

        pid_t ended = waitpid(-1, NULL, looking ? WNOHANG : 0);

        if (looking && ended <= 0) {
            look();
            continue;
        }
        if (ended < 0 && errno == ECHILD)
            pause();
        for (int i = 0; i < nterminals && ended > 0; i++) {
            struct terminal *term = &terminals[i];

            if (term->shell != ended)
                continue;
            term->shell = 0;
            if (term->waits)
                await(term, 1);
            else if (now() - term->started < TOO_SOON)
                term->not_before = now() + HOLD_OFF;
        }
    }
}
