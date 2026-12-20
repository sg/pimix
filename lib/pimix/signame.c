// What signals are called. picolibc's own versions of these functions are built with its
// numbering of signals, which is not the one Pimix uses.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct {
    const char *name;
    const char *text;
} signals[_NSIG] = {
    [SIGHUP] = {"HUP", "Hangup"},
    [SIGINT] = {"INT", "Interrupt"},
    [SIGQUIT] = {"QUIT", "Quit"},
    [SIGILL] = {"ILL", "Illegal instruction"},
    [SIGTRAP] = {"TRAP", "Trace/breakpoint trap"},
    [SIGABRT] = {"ABRT", "Aborted"},
    [SIGBUS] = {"BUS", "Bus error"},
    [SIGFPE] = {"FPE", "Floating point exception"},
    [SIGKILL] = {"KILL", "Killed"},
    [SIGUSR1] = {"USR1", "User defined signal 1"},
    [SIGSEGV] = {"SEGV", "Segmentation fault"},
    [SIGUSR2] = {"USR2", "User defined signal 2"},
    [SIGPIPE] = {"PIPE", "Broken pipe"},
    [SIGALRM] = {"ALRM", "Alarm clock"},
    [SIGTERM] = {"TERM", "Terminated"},
    [SIGSTKFLT] = {"STKFLT", "Stack fault"},
    [SIGCHLD] = {"CHLD", "Child exited"},
    [SIGCONT] = {"CONT", "Continued"},
    [SIGSTOP] = {"STOP", "Stopped (signal)"},
    [SIGTSTP] = {"TSTP", "Stopped"},
    [SIGTTIN] = {"TTIN", "Stopped (tty input)"},
    [SIGTTOU] = {"TTOU", "Stopped (tty output)"},
    [SIGURG] = {"URG", "Urgent I/O condition"},
    [SIGXCPU] = {"XCPU", "CPU time limit exceeded"},
    [SIGXFSZ] = {"XFSZ", "File size limit exceeded"},
    [SIGVTALRM] = {"VTALRM", "Virtual timer expired"},
    [SIGPROF] = {"PROF", "Profiling timer expired"},
    [SIGWINCH] = {"WINCH", "Window changed"},
    [SIGIO] = {"IO", "I/O possible"},
    [SIGPWR] = {"PWR", "Power failure"},
    [SIGSYS] = {"SYS", "Bad system call"},
};

char *strsignal(int sig)
{
    static char unknown[32];

    if (sig > 0 && sig < _NSIG && signals[sig].text)
        return (char *)signals[sig].text;
    snprintf(unknown, sizeof unknown, "Unknown signal %d", sig);
    return unknown;
}

int sig2str(int sig, char *str)
{
    if (sig <= 0 || sig >= _NSIG || !signals[sig].name)
        return -1;
    strcpy(str, signals[sig].name);
    return 0;
}

int str2sig(const char *restrict str, int *restrict sig)
{
    char *end;
    long number;

    for (int i = 1; i < _NSIG; i++)
        if (signals[i].name && !strcmp(signals[i].name, str)) {
            *sig = i;
            return 0;
        }
    // the number of a signal, in decimal, is accepted as well
    if (*str < '0' || *str > '9')
        return -1;
    number = strtol(str, &end, 10);
    if (*end || number <= 0 || number >= _NSIG || !signals[number].name)
        return -1;
    *sig = (int)number;
    return 0;
}
