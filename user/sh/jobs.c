// Signals and jobs: what the shell does when a signal reaches it, the commands set by trap,
// and the processes it has started, in the foreground and in the background.

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "exec.h"
#include "input.h"
#include "sh.h"

// ---- signals by name

static const struct {
    const char *name;
    int sig;
} signal_names[] = {
    { "EXIT", 0 },        { "HUP", SIGHUP },   { "INT", SIGINT },   { "QUIT", SIGQUIT }, { "ILL", SIGILL },
    { "ABRT", SIGABRT },  { "FPE", SIGFPE },   { "KILL", SIGKILL }, { "BUS", SIGBUS },   { "SEGV", SIGSEGV },
    { "PIPE", SIGPIPE },  { "ALRM", SIGALRM }, { "TERM", SIGTERM }, { "USR1", SIGUSR1 }, { "USR2", SIGUSR2 },
    { "CHLD", SIGCHLD },  { "CONT", SIGCONT }, { "STOP", SIGSTOP }, { "TSTP", SIGTSTP }, { "TTIN", SIGTTIN },
    { "TTOU", SIGTTOU },  { "WINCH", SIGWINCH },
};

#define SIGNAL_NAMES (sizeof signal_names / sizeof signal_names[0])
// one more than the highest signal a trap can be set for
#define TRAPS        32

// A signal's number from its name, with or without SIG, or from the number itself; -1 if
// there is no such signal.
static int signal_number(const char *text)
{
    char *end;
    long n = strtol(text, &end, 10);

    if (*text && !*end)
        return n >= 0 && n < TRAPS ? (int)n : -1;
    if (strncasecmp(text, "SIG", 3) == 0)
        text += 3;
    for (size_t i = 0; i < SIGNAL_NAMES; i++)
        if (strcasecmp(text, signal_names[i].name) == 0)
            return signal_names[i].sig;
    return -1;
}

static int signal_listed(int sig)
{
    for (size_t i = 0; i < SIGNAL_NAMES; i++)
        if (signal_names[i].sig == sig)
            return 1;
    return 0;
}

static const char *signal_name(int sig)
{
    static char number[12];

    for (size_t i = 0; i < SIGNAL_NAMES; i++)
        if (signal_names[i].sig == sig)
            return signal_names[i].name;
    snprintf(number, sizeof number, "%d", sig);
    return number;
}

// ---- what the shell does about a signal

// The commands set by trap for each signal: NULL for none, "" to ignore it. 0 is for EXIT.
static char *traps[TRAPS];
static volatile sig_atomic_t trap_pending[TRAPS];
static volatile sig_atomic_t trap_any;
// the signals that were ignored when the shell started, and those it ignores for its own sake,
// which the programs it starts are not to ignore
static unsigned long ignored_at_start, ignored_by_shell;

static void on_interrupt(int sig)
{
    (void)sig;
    sh.interrupted = 1;
    input_signal();
}

static void on_trap(int sig)
{
    trap_pending[sig] = 1;
    trap_any = 1;
    input_signal();
}

// Without SA_RESTART, so that a read or a wait the signal arrives in is cut short and the
// shell gets to act on it.
static void set_handler(int sig, void (*handler)(int))
{
    struct sigaction act;

    memset(&act, 0, sizeof act);
    act.sa_handler = handler;
    sigemptyset(&act.sa_mask);
    sigaction(sig, &act, NULL);
}

// Makes a signal do what the shell now wants of it: what trap set, or failing that what
// suits a shell that someone is typing at.
static void signal_settle(int sig)
{
    const char *action = traps[sig];
    unsigned long bit = 1ul << sig;

    ignored_by_shell &= ~bit;
    // one that was ignored when a script started stays ignored, whatever the script says
    if ((ignored_at_start & bit) && !sh.interactive)
        return;
    if (action && !*action) {
        set_handler(sig, SIG_IGN);
    } else if (action) {
        set_handler(sig, on_trap);
    } else if (sh.interactive && sig == SIGINT) {
        set_handler(sig, on_interrupt);
    } else if ((sh.interactive && (sig == SIGQUIT || sig == SIGTERM)) ||
               (sh.monitor && (sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU))) {
        set_handler(sig, SIG_IGN);
        if (!(ignored_at_start & bit))
            ignored_by_shell |= bit;
    } else {
        set_handler(sig, (ignored_at_start & bit) ? SIG_IGN : SIG_DFL);
    }
}

void traps_run(void)
{
    static int running;

    if (!trap_any || running || sh.unwind != U_NONE)
        return;
    running = 1;
    trap_any = 0;
    for (int sig = 1; sig < TRAPS; sig++) {
        if (!trap_pending[sig])
            continue;
        trap_pending[sig] = 0;
        if (traps[sig] && *traps[sig]) {
            // a copy, because the commands may themselves change the trap
            char *text = xstrdup(traps[sig]);
            struct input *in = input_string(text);
            int status = sh.status;

            run_input(in);
            input_free(in);
            free(text);
            // the commands leave $? as it was, unless they end the shell
            if (sh.unwind != U_EXIT)
                sh.status = status;
            else
                break;
        }
    }
    running = 0;
}

int trap_waiting(void)
{
    for (int sig = 1; trap_any && sig < TRAPS; sig++)
        if (trap_pending[sig])
            return sig;
    return 0;
}

void trap_exit_run(void)
{
    char *text = traps[0];

    if (!text)
        return;
    traps[0] = NULL;
    if (*text) {
        struct input *in = input_string(text);
        int status = sh.status;

        sh.unwind = U_NONE;
        sh.fatal = 0;
        run_input(in);
        input_free(in);
        if (sh.unwind != U_EXIT)
            sh.status = status;
    }
    free(text);
}

static void print_trap(struct buf *out, int sig)
{
    buf_puts(out, "trap -- ");
    quote(out, traps[sig]);
    buf_printf(out, " %s\n", signal_name(sig));
}

int b_trap(int argc, char **argv)
{
    int first = 1, status = 0;

    if (first < argc && strcmp(argv[first], "--") == 0)
        first++;
    if (first == argc) {
        struct buf out = { 0 };

        // in the order of the list of names, which unlike the numbers is the same everywhere
        buf_reset(&out);
        for (size_t i = 0; i < SIGNAL_NAMES; i++)
            if (traps[signal_names[i].sig])
                print_trap(&out, signal_names[i].sig);
        for (int sig = 1; sig < TRAPS; sig++)
            if (traps[sig] && !signal_listed(sig))
                print_trap(&out, sig);
        write_all(1, out.s, out.len);
        buf_free(&out);
        return 0;
    }
    if (strcmp(argv[first], "-l") == 0) {
        struct buf out = { 0 };

        buf_reset(&out);
        for (size_t i = 1; i < SIGNAL_NAMES; i++)
            buf_printf(&out, "%2d %s\n", signal_names[i].sig, signal_names[i].name);
        write_all(1, out.s, out.len);
        buf_free(&out);
        return 0;
    }

    // with a number or "-" first, or one argument alone, the signals go back to what they were
    const char *action = argv[first];
    char *end;

    strtol(action, &end, 10);
    if (strcmp(action, "-") == 0 || (*action && !*end) || first + 1 == argc)
        action = NULL;
    if (action || strcmp(argv[first], "-") == 0)
        first++;

    for (int i = first; i < argc; i++) {
        int sig = signal_number(argv[i]);

        if (sig < 0) {
            warn("trap: %s: no such signal", argv[i]);
            status = 1;
            continue;
        }
        if (sig == SIGKILL || sig == SIGSTOP) {
            warn("trap: %s cannot be caught or ignored", argv[i]);
            status = 1;
            continue;
        }
        free(traps[sig]);
        traps[sig] = action ? xstrdup(action) : NULL;
        if (sig)
            signal_settle(sig);
    }
    return status;
}

// ---- jobs

enum job_state { J_RUNNING, J_STOPPED, J_DONE };

// as many as one pipeline may have commands
#define JOB_PROCESSES 24

struct job {
    // 0 until the job is one the user can refer to: in the background, or stopped
    int id;
    // the process group its processes are in, or 0 if they were left in the shell's
    pid_t pgid;
    enum job_state state;
    // what the user was last told of it
    enum job_state reported;
    int stop_signal;
    int background;
    // later for the one more recently stopped or put in the background
    unsigned order;
    char *text;
    struct termios modes;
    int has_modes;
    int count;
    struct {
        pid_t pid;
        int ended;
        // what waitpid() said of it
        int status;
    } process[JOB_PROCESSES];
};

#define JOBS_MAX 32

static struct job *jobs[JOBS_MAX];
static unsigned job_order;
// the job that the processes now being started belong to, if any
static struct job *launching;
static struct termios shell_modes;
static pid_t initial_pgid;

static void job_free(struct job *j)
{
    if (!j)
        return;
    for (int i = 0; i < JOBS_MAX; i++)
        if (jobs[i] == j)
            jobs[i] = NULL;
    if (launching == j)
        launching = NULL;
    free(j->text);
    free(j);
}

struct job *job_begin(const struct node *n, int background)
{
    struct job *j = xmalloc(sizeof *j);
    struct buf text = { 0 };

    memset(j, 0, sizeof *j);
    buf_reset(&text);
    if (n)
        unparse(n, &text);
    j->text = text.s;
    j->background = background;
    launching = j;
    return j;
}

void job_launched(void)
{
    launching = NULL;
}

// Puts the job among those the user can refer to. Returns -1 if there is no room, in which
// case it is left to run with nothing keeping track of it.
static int job_register(struct job *j)
{
    int slot = -1, highest = 0;

    if (j->id)
        return 0;
    for (int pass = 0; pass < 2 && slot < 0; pass++) {
        for (int i = 0; i < JOBS_MAX; i++) {
            if (!jobs[i]) {
                slot = i;
                break;
            }
        }
        // one that ended and was never asked about makes room
        for (int i = 0; slot < 0 && pass == 0 && i < JOBS_MAX; i++) {
            if (jobs[i]->state == J_DONE) {
                job_free(jobs[i]);
                break;
            }
        }
    }
    if (slot < 0)
        return -1;
    for (int i = 0; i < JOBS_MAX; i++)
        if (jobs[i] && jobs[i]->id > highest)
            highest = jobs[i]->id;
    j->id = highest + 1;
    j->order = ++job_order;
    jobs[slot] = j;
    return 0;
}

// The job the user most likely means: the one last stopped, or else last put in the
// background. With skip, the one after that.
static struct job *job_current(const struct job *skip)
{
    struct job *best = NULL;

    for (int i = 0; i < JOBS_MAX; i++) {
        struct job *j = jobs[i];

        if (!j || j == skip || j->state == J_DONE)
            continue;
        if (!best || (j->state == J_STOPPED) > (best->state == J_STOPPED) ||
            ((j->state == J_STOPPED) == (best->state == J_STOPPED) && j->order > best->order))
            best = j;
    }
    return best;
}

static struct job *job_by_spec(const char *spec)
{
    struct job *found = NULL;
    char *end;

    if (*spec != '%')
        return NULL;
    spec++;
    if (!*spec || strcmp(spec, "%") == 0 || strcmp(spec, "+") == 0)
        return job_current(NULL);
    if (strcmp(spec, "-") == 0)
        return job_current(job_current(NULL));

    long id = strtol(spec, &end, 10);
    int anywhere = *spec == '?';

    for (int i = 0; i < JOBS_MAX; i++) {
        struct job *j = jobs[i];

        if (!j)
            continue;
        if (!*end ? j->id == id : anywhere ? strstr(j->text, spec + 1) != NULL : strncmp(j->text, spec, strlen(spec)) == 0) {
            // text that fits more than one job says nothing
            if (found)
                return NULL;
            found = j;
        }
    }
    return found;
}

static struct job *job_of_pid(pid_t pid, int *index)
{
    for (int i = 0; i < JOBS_MAX; i++) {
        for (int k = 0; jobs[i] && k < jobs[i]->count; k++) {
            if (jobs[i]->process[k].pid == pid) {
                if (index)
                    *index = k;
                return jobs[i];
            }
        }
    }
    return NULL;
}

// Takes note of what waitpid() said of one of a job's processes.
static void job_note(struct job *j, int index, int status)
{
    if (WIFSTOPPED(status)) {
        j->state = J_STOPPED;
        j->stop_signal = WSTOPSIG(status);
        return;
    }
#ifdef WIFCONTINUED
    if (WIFCONTINUED(status)) {
        if (j->state == J_STOPPED)
            j->state = j->reported = J_RUNNING;
        return;
    }
#endif
    j->process[index].ended = 1;
    j->process[index].status = status;
    for (int k = 0; k < j->count; k++)
        if (!j->process[k].ended)
            return;
    j->state = J_DONE;
}

// The status a command has from what waitpid() said, without a word to the user.
static int quiet_status(int status)
{
    return WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
}

static int job_status(const struct job *j)
{
    if (j->state == J_STOPPED)
        return 128 + j->stop_signal;
    return j->count ? quiet_status(j->process[j->count - 1].status) : 0;
}

static void job_describe(struct buf *out, const struct job *j, int with_pid)
{
    const struct job *current = job_current(NULL);
    char mark = j == current ? '+' : j == job_current(current) ? '-' : ' ';
    char state[48];

    if (j->state == J_STOPPED) {
        snprintf(state, sizeof state, "Stopped");
    } else if (j->state == J_RUNNING) {
        snprintf(state, sizeof state, "Running");
    } else {
        int last = j->process[j->count - 1].status;

        if (WIFSIGNALED(last)) {
            const char *what = strsignal(WTERMSIG(last));

            snprintf(state, sizeof state, "%s", what ? what : "Killed");
        } else if (WEXITSTATUS(last)) {
            snprintf(state, sizeof state, "Done(%d)", WEXITSTATUS(last));
        } else {
            snprintf(state, sizeof state, "Done");
        }
    }
    buf_printf(out, "[%d]%c  ", j->id, mark);
    if (with_pid)
        buf_printf(out, "%d ", (int)j->process[0].pid);
    buf_printf(out, "%-22s %s\n", state, j->text);
}

static void job_announce(const struct job *j)
{
    struct buf out = { 0 };

    buf_reset(&out);
    job_describe(&out, j, 0);
    write_all(2, out.s, out.len);
    buf_free(&out);
}

int shell_spawn(pid_t *pid, const char *path, char **argv, char **env)
{
    struct job *j = launching;
    posix_spawnattr_t attr;
    sigset_t defaults;
    short flags = 0;
    unsigned long reset = ignored_by_shell;
    // without job control, a command in the background is out of reach of the keys that
    // interrupt the one in the foreground
    int deaf = j && j->background && !sh.monitor;

    if (posix_spawnattr_init(&attr))
        return ENOMEM;
    if (j && sh.monitor) {
        flags |= POSIX_SPAWN_SETPGROUP;
        posix_spawnattr_setpgroup(&attr, j->pgid);
#ifdef POSIX_SPAWN_TCSETPGROUP
        if (!j->background) {
            flags |= POSIX_SPAWN_TCSETPGROUP;
            posix_spawnattr_tcsetpgrp_np(&attr, sh.tty_fd);
        }
#endif
    } else {
        // what is not a job of its own cannot be stopped from the keyboard, since nothing
        // would ever continue it
        reset &= ~(1ul << SIGTSTP | 1ul << SIGTTIN | 1ul << SIGTTOU);
    }
    if (deaf) {
        reset &= ~(1ul << SIGINT | 1ul << SIGQUIT);
        set_handler(SIGINT, SIG_IGN);
        set_handler(SIGQUIT, SIG_IGN);
    }
    sigemptyset(&defaults);
    for (int sig = 1; sig < TRAPS; sig++)
        if (reset & (1ul << sig))
            sigaddset(&defaults, sig);
    if (reset) {
        flags |= POSIX_SPAWN_SETSIGDEF;
        posix_spawnattr_setsigdefault(&attr, &defaults);
    }
    posix_spawnattr_setflags(&attr, flags);

    int err = posix_spawn(pid, path, NULL, &attr, argv, env);

    posix_spawnattr_destroy(&attr);
    if (deaf) {
        signal_settle(SIGINT);
        signal_settle(SIGQUIT);
    }
    if (!err && j && j->count < JOB_PROCESSES) {
        j->process[j->count++].pid = *pid;
        if (sh.monitor && !j->pgid)
            j->pgid = *pid;
    }
    return err;
}

struct job *job_launching(void)
{
    return launching;
}

void job_set_launching(struct job *j)
{
    launching = j;
}

// The terminal goes back to the shell, as it was when the shell last had it.
static void take_terminal(struct job *j, int keep_modes)
{
    if (!sh.monitor)
        return;
    tcsetpgrp(sh.tty_fd, sh.pgid);
    if (keep_modes) {
        // a program that ended as it meant to leaves the terminal as it wants it left
        tcgetattr(sh.tty_fd, &shell_modes);
    } else {
        if (j && tcgetattr(sh.tty_fd, &j->modes) == 0)
            j->has_modes = 1;
        tcsetattr(sh.tty_fd, TCSADRAIN, &shell_modes);
    }
}

// Waits for a job in the foreground until all of it has ended or it is stopped; returns its
// status. A job that has ended is forgotten.
static int job_wait(struct job *j)
{
    int status, signaled = 0;

    for (int i = 0; i < j->count && j->state != J_STOPPED; i++) {
        while (!j->process[i].ended) {
            int got_status = 0;
            pid_t got = waitpid(j->process[i].pid, &got_status, sh.monitor && j->pgid ? WUNTRACED : 0);

            // a signal the shell has a trap for is acted on once the command is over
            if (got < 0 && errno == EINTR)
                continue;
            if (got < 0) {
                j->process[i].ended = 1;
                j->process[i].status = 127 << 8;
                continue;
            }
            job_note(j, i, got_status);
            if (j->state == J_STOPPED)
                break;
        }
    }

    if (j->state == J_STOPPED) {
        take_terminal(j, 0);
        j->background = 1;
        if (job_register(j) < 0) {
            // with nowhere to keep it, it cannot be left stopped for ever
            kill(-j->pgid, SIGCONT);
            status = 128 + j->stop_signal;
            job_free(j);
            return status;
        }
        j->order = ++job_order;
        j->reported = J_STOPPED;
        if (sh.interactive) {
            write_all(2, "\n", 1);
            job_announce(j);
        }
        return 128 + j->stop_signal;
    }

    for (int i = 0; i < j->count; i++) {
        // says what went wrong with any that a signal ended
        status_of(j->process[i].status);
        signaled |= WIFSIGNALED(j->process[i].status);
    }
    status = job_status(j);
    take_terminal(j, !signaled);
    // the key that ended the command also ends whatever loop or list it was part of
    if (sh.interactive && j->count && WIFSIGNALED(j->process[j->count - 1].status) &&
        WTERMSIG(j->process[j->count - 1].status) == SIGINT)
        sh.interrupted = 1;
    job_free(j);
    return status;
}

int job_finish(struct job *j, int status)
{
    if (launching == j)
        launching = NULL;
    if (!j->count) {
        job_free(j);
        return status;
    }
    return job_wait(j);
}

int job_background(struct job *j, int status)
{
    if (launching == j)
        launching = NULL;
    if (!j->count) {
        job_free(j);
        return status;
    }
    sh.last_bg = j->process[j->count - 1].pid;
    if (job_register(j) < 0) {
        job_free(j);
        return 0;
    }
    if (sh.interactive) {
        char line[48];
        int len = snprintf(line, sizeof line, "[%d] %d\n", j->id, (int)sh.last_bg);

        write_all(2, line, (size_t)len);
    }
    return 0;
}

int status_of(int wait_status)
{
    if (WIFEXITED(wait_status))
        return WEXITSTATUS(wait_status);
    if (WIFSIGNALED(wait_status)) {
        int sig = WTERMSIG(wait_status);

        // said for the signals that mean something went wrong in the program
        if (sig != SIGINT && sig != SIGPIPE) {
            const char *what = strsignal(sig);
            struct buf line = { 0 };

            buf_printf(&line, "%s\n", what ? what : "Killed by a signal");
            write_all(2, line.s, line.len);
            buf_free(&line);
        }
        return 128 + sig;
    }
    return 1;
}

int wait_for(pid_t pid)
{
    int status;

    for (;;) {
        pid_t got = waitpid(pid, &status, 0);

        if (got < 0 && errno == EINTR)
            continue;
        return got < 0 ? 127 : status_of(status);
    }
}

void jobs_reap(void)
{
    int status, index = 0;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED)) > 0) {
        struct job *j = job_of_pid(pid, &index);

        if (j)
            job_note(j, index, status);
    }
}

void jobs_notify(void)
{
    for (int i = 0; i < JOBS_MAX; i++) {
        struct job *j = jobs[i];

        if (!j || j->state == j->reported)
            continue;
        j->reported = j->state;
        if (j->state == J_RUNNING)
            continue;
        if (j->state == J_STOPPED)
            j->order = ++job_order;
        job_announce(j);
        if (j->state == J_DONE)
            job_free(j);
    }
}

void jobs_init(void)
{
    int fd = open("/dev/tty", O_RDWR);

    if (fd < 0 && isatty(2))
        fd = dup(2);
    if (fd < 0)
        return;
    // out of the way of the descriptors a command may use, and not passed on
    int keep = fcntl(fd, F_DUPFD_CLOEXEC, 10);
    close(fd);
    if (keep < 0)
        return;
    if (tcgetpgrp(keep) < 0) {
        close(keep);
        return;
    }
    // a shell started in the background stops here until it is brought to the foreground
    while (tcgetpgrp(keep) != getpgrp())
        kill(0, SIGTTIN);

    sh.tty_fd = keep;
    sh.monitor = 1;
    signal_settle(SIGTSTP);
    signal_settle(SIGTTIN);
    signal_settle(SIGTTOU);
    // a group of its own, apart from whatever started it
    initial_pgid = getpgrp();
    if (initial_pgid != getpid() && setpgid(0, 0) == 0)
        tcsetpgrp(keep, getpid());
    sh.pgid = getpgrp();
    tcgetattr(keep, &shell_modes);
}

void signals_init(void)
{
    for (int sig = 1; sig < TRAPS; sig++) {
        struct sigaction old;

        if (sigaction(sig, NULL, &old) == 0 && old.sa_handler == SIG_IGN)
            ignored_at_start |= 1ul << sig;
    }
    if (sh.interactive) {
        signal_settle(SIGINT);
        signal_settle(SIGQUIT);
        signal_settle(SIGTERM);
        jobs_init();
    }
}

void jobs_exit(void)
{
    if (!sh.monitor)
        return;
    // what is left stopped would stay so for ever with no shell to continue it
    for (int i = 0; i < JOBS_MAX; i++) {
        if (jobs[i] && jobs[i]->state == J_STOPPED && jobs[i]->pgid) {
            kill(-jobs[i]->pgid, SIGHUP);
            kill(-jobs[i]->pgid, SIGCONT);
        }
    }
    if (initial_pgid != sh.pgid) {
        tcsetpgrp(sh.tty_fd, initial_pgid);
        setpgid(0, initial_pgid);
    }
}

// ---- the commands for jobs

int b_jobs(int argc, char **argv)
{
    struct buf out = { 0 };
    int with_pid = 0, only_pid = 0, first = 1, status = 0;
    struct job *chosen[JOBS_MAX];
    int nchosen = 0;

    for (; first < argc && argv[first][0] == '-' && argv[first][1]; first++) {
        if (strcmp(argv[first], "-l") == 0)
            with_pid = 1;
        else if (strcmp(argv[first], "-p") == 0)
            only_pid = 1;
        else {
            warn("jobs: %s: no such option", argv[first]);
            return 2;
        }
    }
    jobs_reap();
    buf_reset(&out);
    // only the jobs given, if any are, each once however often it is given
    for (int i = first; i < argc; i++) {
        struct job *j = job_by_spec(argv[i]);
        int again = 0;

        if (!j) {
            warn("jobs: %s: no such job", argv[i]);
            status = 1;
            continue;
        }
        for (int k = 0; k < nchosen; k++)
            again |= chosen[k] == j;
        if (!again && nchosen < JOBS_MAX)
            chosen[nchosen++] = j;
    }
    for (int i = 0; i < nchosen; i++) {
        struct job *j = chosen[i];

        if (only_pid)
            buf_printf(&out, "%d\n", (int)(j->pgid ? j->pgid : j->process[0].pid));
        else
            job_describe(&out, j, with_pid);
        j->reported = j->state;
        if (j->state == J_DONE)
            job_free(j);
    }
    // or else all of them, in the order they were numbered
    for (int id = 1, left = first >= argc; left; id++) {
        left = 0;
        for (int i = 0; i < JOBS_MAX; i++) {
            struct job *j = jobs[i];

            if (!j)
                continue;
            if (j->id > id)
                left = 1;
            if (j->id != id)
                continue;
            if (only_pid)
                buf_printf(&out, "%d\n", (int)(j->pgid ? j->pgid : j->process[0].pid));
            else
                job_describe(&out, j, with_pid);
            j->reported = j->state;
            if (j->state == J_DONE)
                job_free(j);
        }
    }
    write_all(1, out.s, out.len);
    buf_free(&out);
    return status;
}

// The job that fg or bg is to act on, or NULL with a message.
static struct job *job_argument(const char *command, int argc, char **argv)
{
    struct job *j = argc > 1 ? job_by_spec(argv[1]) : job_current(NULL);

    if (!sh.monitor) {
        warn("%s: there is no job control in this shell", command);
        return NULL;
    }
    jobs_reap();
    if (!j || j->state == J_DONE || !j->pgid) {
        warn("%s: %s: no such job", command, argc > 1 ? argv[1] : "current");
        return NULL;
    }
    return j;
}

int b_fg(int argc, char **argv)
{
    struct job *j = job_argument("fg", argc, argv);
    struct buf out = { 0 };

    if (!j)
        return 1;
    buf_printf(&out, "%s\n", j->text);
    write_all(1, out.s, out.len);
    buf_free(&out);

    j->background = 0;
    tcsetpgrp(sh.tty_fd, j->pgid);
    if (j->state == J_STOPPED && j->has_modes)
        tcsetattr(sh.tty_fd, TCSADRAIN, &j->modes);
    j->state = j->reported = J_RUNNING;
    kill(-j->pgid, SIGCONT);
    return job_wait(j);
}

int b_bg(int argc, char **argv)
{
    struct job *j = job_argument("bg", argc, argv);
    struct buf out = { 0 };

    if (!j)
        return 1;
    buf_printf(&out, "[%d] %s &\n", j->id, j->text);
    write_all(1, out.s, out.len);
    buf_free(&out);
    j->state = j->reported = J_RUNNING;
    kill(-j->pgid, SIGCONT);
    return 0;
}

// Waits until a job has ended, taking note of whatever else ends meanwhile. Returns its status,
// or that of the signal that cut the wait short: one with a trap, or the interrupt key.
static int wait_until_done(struct job *j)
{
    while (j->state == J_RUNNING) {
        int status, index = 0;
        pid_t pid = waitpid(-1, &status, WUNTRACED);

        if (pid < 0 && errno == EINTR) {
            if (trap_waiting())
                return 128 + trap_waiting();
            if (sh.interrupted)
                return 128 + SIGINT;
            continue;
        }
        if (pid < 0)
            return 127;

        struct job *of = job_of_pid(pid, &index);
        if (of)
            job_note(of, index, status);
    }
    return job_status(j);
}

int b_wait(int argc, char **argv)
{
    int status = 0;

    jobs_reap();
    if (argc == 1) {
        for (int i = 0; i < JOBS_MAX; i++) {
            if (!jobs[i])
                continue;
            if (jobs[i]->state == J_RUNNING) {
                status = wait_until_done(jobs[i]);
                if (jobs[i]->state == J_RUNNING)
                    return status;
            }
            if (jobs[i]->state == J_DONE)
                job_free(jobs[i]);
        }
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        struct job *j;
        int index = 0;

        if (argv[i][0] == '%') {
            j = job_by_spec(argv[i]);
            index = j ? j->count - 1 : 0;
        } else {
            char *end;
            long pid = strtol(argv[i], &end, 10);

            if (!*argv[i] || *end || pid <= 0) {
                warn("wait: %s: not a process id", argv[i]);
                status = 2;
                continue;
            }
            j = job_of_pid((pid_t)pid, &index);
        }
        if (!j) {
            status = 127;
            continue;
        }
        status = wait_until_done(j);
        if (j->state == J_RUNNING)
            return status;
        if (j->state == J_DONE) {
            status = quiet_status(j->process[index].status);
            // kept while there are others of its processes that may yet be asked about
            if (index == j->count - 1)
                job_free(j);
        }
    }
    return status;
}

int b_kill(int argc, char **argv)
{
    int sig = SIGTERM, first = 1, status = 0;

    if (argc > 1 && strcmp(argv[1], "-l") == 0) {
        struct buf out = { 0 };

        buf_reset(&out);
        if (argc > 2) {
            // a status says which signal ended the command that gave it
            long n = strtol(argv[2], NULL, 10);

            buf_printf(&out, "%s\n", signal_name((int)(n > 128 ? n - 128 : n)));
        } else {
            for (size_t i = 1; i < SIGNAL_NAMES; i++)
                buf_printf(&out, "%s%s", signal_names[i].name, i + 1 < SIGNAL_NAMES ? " " : "\n");
        }
        write_all(1, out.s, out.len);
        buf_free(&out);
        return 0;
    }
    if (argc > 2 && strcmp(argv[1], "-s") == 0) {
        sig = signal_number(argv[2]);
        first = 3;
    } else if (argc > 1 && argv[1][0] == '-' && argv[1][1] && strcmp(argv[1], "--") != 0) {
        sig = signal_number(argv[1] + 1);
        first = 2;
    }
    if (first < argc && strcmp(argv[first], "--") == 0)
        first++;
    if (sig < 0) {
        warn("kill: %s: no such signal", argv[first - 1][0] == '-' ? argv[first - 1] + 1 : argv[first - 1]);
        return 2;
    }
    if (first >= argc) {
        warn("kill: what to signal was not given");
        return 2;
    }

    for (int i = first; i < argc; i++) {
        int failed;

        if (argv[i][0] == '%') {
            struct job *j = job_by_spec(argv[i]);

            if (!j || j->state == J_DONE) {
                warn("kill: %s: no such job", argv[i]);
                status = 1;
                continue;
            }
            if (j->pgid) {
                failed = kill(-j->pgid, sig) < 0;
            } else {
                failed = 0;
                for (int k = 0; k < j->count; k++)
                    if (!j->process[k].ended && kill(j->process[k].pid, sig) < 0)
                        failed = 1;
            }
            // one that is stopped has to run again to be ended by what it was sent
            if (!failed && j->pgid && j->state == J_STOPPED && (sig == SIGTERM || sig == SIGHUP))
                kill(-j->pgid, SIGCONT);
        } else {
            char *end;
            long pid = strtol(argv[i], &end, 10);

            if (!*argv[i] || *end) {
                warn("kill: %s: not a process id or a job", argv[i]);
                status = 1;
                continue;
            }
            failed = kill((pid_t)pid, sig) < 0;
        }
        if (failed) {
            warn("kill: %s: %s", argv[i], strerror(errno));
            status = 1;
        }
    }
    return status;
}
