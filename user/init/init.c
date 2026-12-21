// The first program. It runs /etc/rc once, then keeps a shell on each terminal listed in
// /etc/ttys for as long as the system is up, and waits for the programs whose parents ended
// before they did. A signal has it stop the machine, after telling every program to end:
//
//   SIGTERM, SIGINT    start again (Ctrl, Alt and Del together send SIGINT)
//   SIGUSR1            stop, with the power left on
//   SIGUSR2, SIGPWR    switch the power off (the power key sends SIGPWR)
//   SIGQUIT            start again as the USB drive that a new system is copied to

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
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

// Each line gives a terminal's device under /dev, what TERM is to be for its shell, and
// "login" if the terminal is to ask for a name and password.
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
        char *how = term ? strtok(NULL, " \t\n") : NULL;

        if (!device || *device == '#')
            continue;
        memset(&terminals[n], 0, sizeof terminals[n]);
        terminals[n].asks = how && !strcmp(how, "login");
        snprintf(terminals[n].device, sizeof terminals[n].device, "/dev/%s", device);
        snprintf(terminals[n].term, sizeof terminals[n].term, "TERM=%s", term ? term : "dumb");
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
        say(on ? on->device : program, strerror(err));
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

static void catch_signals(void)
{
    static const int stops[] = { SIGTERM, SIGINT, SIGUSR1, SIGUSR2, SIGPWR, SIGQUIT };
    struct sigaction action = { .sa_handler = stop };

    // a second request while the machine is being stopped waits, and so is never acted on
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < sizeof stops / sizeof stops[0]; i++)
        sigaddset(&action.sa_mask, stops[i]);
    for (size_t i = 0; i < sizeof stops / sizeof stops[0]; i++)
        sigaction(stops[i], &action, NULL);

    // the alarm is only there to end a wait, so that a terminal held back gets its shell
    action.sa_handler = nothing;
    sigaction(SIGALRM, &action, NULL);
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

    for (;;) {
        time_t t = now(), next = 0;

        for (int i = 0; i < nterminals; i++) {
            struct terminal *term = &terminals[i];

            if (term->shell > 0)
                continue;
            if (t >= term->not_before) {
                // the dash makes it read /etc/profile, as a shell someone has logged in to does
                if (term->asks)
                    term->shell = start(LOGIN, (char *[]){ "login", NULL }, term);
                else
                    term->shell = start(SHELL, (char *[]){ "-sh", NULL }, term);
                term->started = t;
                if (term->shell > 0)
                    continue;
                term->not_before = t + HOLD_OFF;
            }
            if (!next || term->not_before < next)
                next = term->not_before;
        }
        alarm(next ? (unsigned)(next - t) : 0);

        pid_t ended = wait(NULL);

        if (ended < 0 && errno == ECHILD)
            pause();
        for (int i = 0; i < nterminals && ended > 0; i++) {
            struct terminal *term = &terminals[i];

            if (term->shell != ended)
                continue;
            term->shell = 0;
            if (now() - term->started < TOO_SOON)
                term->not_before = now() + HOLD_OFF;
        }
    }
}
