// Signals: handlers, masks, kill(), what a signal does to a system call in progress, stopping
// and continuing, process groups, and what a new program inherits.
//
//   signals             runs the tests
//   signals sleep       sleeps for a minute, for the tests to signal
//   signals spin        computes for ever without a system call
//   signals state       prints the signals it starts with blocked, and whether it ignores two
//   signals bad-return  asks to return from a handler that never ran
//   signals forge       does the same with a made-up record that points into kernel memory

#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <pimix/syscall.h>

extern char **environ;
void __sigreturn(void);

static int failures;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            failures++;                                                               \
            printf("FAIL signals: %s (line %d, errno %d)\n", #cond, __LINE__, errno); \
        }                                                                             \
    } while (0)

static volatile sig_atomic_t calls, last, nested, depth, deepest;
static int wake_fd = -1;

static void count(int sig)
{
    calls++;
    last = sig;
}

static void install(int sig, void (*handler)(int), int flags)
{
    struct sigaction act = { .sa_handler = handler, .sa_flags = flags };

    CHECK(sigaction(sig, &act, NULL) == 0);
}

static pid_t start(const char *mode, const posix_spawnattr_t *attr, const posix_spawn_file_actions_t *actions)
{
    char *argv[] = { "signals", (char *)mode, NULL };
    pid_t pid = -1;
    int err = posix_spawn(&pid, "/bin/signals", actions, attr, argv, environ);

    CHECK(err == 0);
    return err ? -1 : pid;
}

static int status_of(pid_t pid, int options)
{
    int status = -1;
    pid_t got;

    do {
        got = waitpid(pid, &status, options);
    } while (got < 0 && errno == EINTR);
    CHECK(got == pid);
    return status;
}

static void test_handler(void)
{
    sigset_t set, old, pending;

    // a signal a process sends itself has been handled by the time kill() returns
    install(SIGUSR1, count, 0);
    calls = 0;
    CHECK(raise(SIGUSR1) == 0 && calls == 1 && last == SIGUSR1);
    CHECK(kill(getpid(), SIGUSR1) == 0 && calls == 2);

    // while blocked it waits, however many times it is sent
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    CHECK(sigprocmask(SIG_BLOCK, &set, &old) == 0 && !sigismember(&old, SIGUSR1));
    raise(SIGUSR1);
    raise(SIGUSR1);
    CHECK(calls == 2);
    CHECK(sigpending(&pending) == 0 && sigismember(&pending, SIGUSR1) && !sigismember(&pending, SIGUSR2));
    CHECK(sigprocmask(SIG_UNBLOCK, &set, &old) == 0 && sigismember(&old, SIGUSR1));
    CHECK(calls == 3);
    CHECK(sigpending(&pending) == 0 && !sigismember(&pending, SIGUSR1));

    // neither of these two can be blocked, handled or ignored
    sigfillset(&set);
    CHECK(sigprocmask(SIG_SETMASK, &set, NULL) == 0 && sigprocmask(SIG_SETMASK, &old, &set) == 0);
    CHECK(!sigismember(&set, SIGKILL) && !sigismember(&set, SIGSTOP) && sigismember(&set, SIGTERM));
    CHECK(signal(SIGKILL, count) == SIG_ERR && errno == EINVAL);
    CHECK(signal(SIGSTOP, SIG_IGN) == SIG_ERR && errno == EINVAL);
    CHECK(signal(0, count) == SIG_ERR && signal(NSIG, count) == SIG_ERR);
    CHECK(sigprocmask(77, &set, NULL) == -1 && errno == EINVAL);

    // signal() says what was there before, and ignoring throws away one that was waiting
    CHECK(signal(SIGUSR1, SIG_IGN) == count && signal(SIGUSR1, SIG_DFL) == SIG_IGN);
    install(SIGUSR1, count, 0);
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    raise(SIGUSR1);
    signal(SIGUSR1, SIG_IGN);
    signal(SIGUSR1, count);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    CHECK(calls == 3);

    // one that asks for it is handled once only
    install(SIGUSR2, count, SA_RESETHAND);
    raise(SIGUSR2);
    CHECK(calls == 4 && last == SIGUSR2 && signal(SIGUSR2, SIG_IGN) == SIG_DFL);
    raise(SIGUSR2);
    CHECK(calls == 4);
    signal(SIGUSR2, SIG_DFL);
}

static void again(int sig)
{
    depth++;
    if (depth > deepest)
        deepest = depth;
    if (nested++ < 2)
        raise(sig);
    depth--;
}

static void other(int sig)
{
    (void)sig;
    // SIGUSR2 is in the mask this handler asked for, so it waits until the handler is done
    raise(SIGUSR2);
    CHECK(calls == 0);
}

static void test_names(void)
{
    char name[SIG2STR_MAX];
    int sig = 0;

    // the numbers are the ones Linux has, where they differ from picolibc's own
    CHECK(SIGBUS == 7 && SIGUSR1 == 10 && SIGUSR2 == 12 && SIGCHLD == 17 && SIGCONT == 18);
    CHECK(SIGSTOP == 19 && SIGTSTP == 20 && SIGURG == 23 && SIGIO == 29 && SIGSYS == 31);
    CHECK(!strcmp(strsignal(SIGBUS), "Bus error") && !strcmp(strsignal(SIGUSR1), "User defined signal 1"));
    CHECK(!strcmp(strsignal(SIGTSTP), "Stopped") && !strcmp(strsignal(77), "Unknown signal 77"));
    CHECK(sig2str(SIGCHLD, name) == 0 && !strcmp(name, "CHLD") && sig2str(0, name) < 0 && sig2str(32, name) < 0);
    CHECK(str2sig("CONT", &sig) == 0 && sig == SIGCONT && str2sig("19", &sig) == 0 && sig == SIGSTOP);
    CHECK(str2sig("SIGCONT", &sig) < 0 && str2sig("32", &sig) < 0 && str2sig("", &sig) < 0);
}

static void test_nesting(void)
{
    struct sigaction act = { .sa_handler = other };

    // a handler is not interrupted by its own signal unless it asks to be
    nested = deepest = 0;
    install(SIGUSR1, again, 0);
    raise(SIGUSR1);
    CHECK(nested == 3 && deepest == 1);
    nested = deepest = 0;
    install(SIGUSR1, again, SA_NODEFER);
    raise(SIGUSR1);
    CHECK(nested == 3 && deepest == 3);

    calls = 0;
    install(SIGUSR2, count, 0);
    sigemptyset(&act.sa_mask);
    sigaddset(&act.sa_mask, SIGUSR2);
    CHECK(sigaction(SIGUSR1, &act, NULL) == 0);
    raise(SIGUSR1);
    CHECK(calls == 1);

    sigset_t now;
    CHECK(sigprocmask(SIG_BLOCK, NULL, &now) == 0 && now == 0);
    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
}

static void test_kill(void)
{
    pid_t pid = start("sleep", NULL, NULL);
    int status;

    CHECK(kill(pid, 0) == 0);
    CHECK(kill(pid, SIGTERM) == 0);
    status = status_of(pid, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    CHECK(kill(pid, 0) == -1 && errno == ESRCH);
    CHECK(kill(pid, SIGTERM) == -1 && errno == ESRCH);
    CHECK(kill(getpid(), NSIG) == -1 && errno == EINVAL);
    CHECK(kill(-30000, SIGTERM) == -1 && errno == ESRCH);

    // one that computes without ever asking the kernel for anything is ended all the same
    pid = start("spin", NULL, NULL);
    usleep(50000);
    CHECK(kill(pid, SIGINT) == 0);
    status = status_of(pid, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGINT);

    // one that is ended before it has run at all
    pid = start("state", NULL, NULL);
    CHECK(kill(pid, SIGKILL) == 0);
    status = status_of(pid, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

    // nothing a program sends can end init
    CHECK(kill(1, SIGKILL) == 0 || errno == ESRCH);
}

static void wake(int sig)
{
    calls++;
    last = sig;
    if (wake_fd >= 0)
        write(wake_fd, "w", 1);
}

static void test_interrupted_calls(void)
{
    struct timespec ask = { .tv_sec = 30 }, left = { 0 };
    int fds[2];
    char c = 0;

    CHECK(pipe(fds) == 0);

    // a read that a signal cuts short fails, unless the handler asked for it to go on
    calls = 0;
    wake_fd = -1;
    install(SIGALRM, wake, 0);
    CHECK(alarm(1) == 0);
    CHECK(read(fds[0], &c, 1) == -1 && errno == EINTR && calls == 1 && last == SIGALRM);

    wake_fd = fds[1];
    install(SIGALRM, wake, SA_RESTART);
    alarm(1);
    CHECK(read(fds[0], &c, 1) == 1 && c == 'w' && calls == 2);
    wake_fd = -1;

    // a sleep is never begun again, and says how much of it was left
    install(SIGALRM, wake, SA_RESTART);
    alarm(1);
    CHECK(nanosleep(&ask, &left) == -1 && errno == EINTR && calls == 3);
    CHECK(left.tv_sec >= 27 && left.tv_sec <= 29);
    alarm(1);
    CHECK(pause() == -1 && errno == EINTR && calls == 4);

    // asking again says how long the earlier request had to run, and 0 withdraws it
    CHECK(alarm(10) == 0);
    unsigned was = alarm(0);
    CHECK(was == 9 || was == 10);
    usleep(20000);
    CHECK(calls == 4);

    // waiting for a child is cut short too
    pid_t pid = start("sleep", NULL, NULL);
    int status = 0;
    install(SIGALRM, wake, 0);
    alarm(1);
    CHECK(waitpid(pid, &status, 0) == -1 && errno == EINTR && calls == 5);
    kill(pid, SIGKILL);
    status_of(pid, 0);

    // with nothing to handle it, the alarm ends the process
    pid = start("alarm", NULL, NULL);
    status = status_of(pid, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM);

    signal(SIGALRM, SIG_DFL);
    close(fds[0]);
    close(fds[1]);
}

static void test_suspend(void)
{
    sigset_t block, none, now;

    // sigsuspend() lets in what the mask it is given allows, and puts the old mask back
    calls = 0;
    install(SIGUSR1, count, 0);
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigemptyset(&none);
    CHECK(sigprocmask(SIG_BLOCK, &block, NULL) == 0);
    raise(SIGUSR1);
    CHECK(calls == 0);
    CHECK(sigsuspend(&none) == -1 && errno == EINTR && calls == 1);
    CHECK(sigprocmask(SIG_BLOCK, NULL, &now) == 0 && sigismember(&now, SIGUSR1));
    raise(SIGUSR1);
    CHECK(calls == 1);
    CHECK(sigprocmask(SIG_UNBLOCK, &block, NULL) == 0 && calls == 2);
    signal(SIGUSR1, SIG_DFL);
}

static void test_children(void)
{
    sigset_t block;
    pid_t pid;
    int status;

    // a parent is told when a child ends, stops or is continued
    calls = 0;
    install(SIGCHLD, count, SA_RESTART);
    pid = start("sleep", NULL, NULL);
    CHECK(kill(pid, SIGSTOP) == 0);
    status = status_of(pid, WUNTRACED);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP && calls == 1 && last == SIGCHLD);
    // once only, and not to a caller that did not ask about stopped children
    CHECK(waitpid(pid, &status, WUNTRACED | WNOHANG) == 0);

    // what would end it waits until it is continued; SIGKILL does not
    CHECK(kill(pid, SIGTERM) == 0);
    usleep(30000);
    CHECK(waitpid(pid, &status, WNOHANG) == 0);
    CHECK(kill(pid, SIGCONT) == 0);
    status = status_of(pid, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);

    pid = start("sleep", NULL, NULL);
    kill(pid, SIGTSTP);
    status = status_of(pid, WUNTRACED);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGTSTP);
    kill(pid, SIGCONT);
    status = status_of(pid, WCONTINUED);
    CHECK(WIFCONTINUED(status) && !WIFSTOPPED(status) && !WIFEXITED(status) && !WIFSIGNALED(status));
    CHECK(waitpid(pid, &status, WCONTINUED | WNOHANG) == 0);
    // being stopped and continued does not end the sleep it was in
    usleep(50000);
    CHECK(waitpid(pid, &status, WNOHANG) == 0);
    kill(pid, SIGSTOP);
    status_of(pid, WUNTRACED);
    kill(pid, SIGKILL);
    status = status_of(pid, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(calls >= 5);

    // a parent that asked not to be is told only of children that end
    calls = 0;
    install(SIGCHLD, count, SA_RESTART | SA_NOCLDSTOP);
    pid = start("sleep", NULL, NULL);
    kill(pid, SIGSTOP);
    status_of(pid, WUNTRACED);
    kill(pid, SIGCONT);
    status_of(pid, WCONTINUED);
    CHECK(calls == 0);
    kill(pid, SIGKILL);
    status_of(pid, 0);
    CHECK(calls == 1);

    // one that is blocked while the child ends is handled when it is let in
    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    sigprocmask(SIG_BLOCK, &block, NULL);
    pid = start("state", NULL, NULL);
    status_of(pid, 0);
    CHECK(calls == 1);
    sigprocmask(SIG_UNBLOCK, &block, NULL);
    CHECK(calls == 2);
    signal(SIGCHLD, SIG_DFL);
}

static void test_groups(void)
{
    posix_spawnattr_t attr;
    pid_t self = getpid(), group = getpgrp(), a, b;
    int status;

    CHECK(group > 0 && getpgid(0) == group && getpgid(self) == group && getsid(0) > 0);
    CHECK(getpgid(30000) == -1 && errno == ESRCH);

    // two children in a group of their own, which one signal reaches and this process is not in
    CHECK(posix_spawnattr_init(&attr) == 0);
    CHECK(posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP) == 0);
    CHECK(posix_spawnattr_setpgroup(&attr, 0) == 0);
    a = start("sleep", &attr, NULL);
    CHECK(getpgid(a) == a);
    CHECK(posix_spawnattr_setpgroup(&attr, a) == 0);
    b = start("sleep", &attr, NULL);
    CHECK(getpgid(b) == a && getsid(b) == getsid(0));
    CHECK(waitpid(-a, &status, WNOHANG) == 0);
    CHECK(waitpid(0, &status, WNOHANG) == -1 && errno == ECHILD);
    CHECK(kill(-a, SIGTERM) == 0);
    for (int i = 0; i < 2; i++) {
        pid_t got = waitpid(-a, &status, 0);

        CHECK((got == a || got == b) && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    }
    CHECK(waitpid(-a, &status, 0) == -1 && errno == ECHILD);
    CHECK(kill(-a, SIGTERM) == -1 && errno == ESRCH);

    // A group whose first process has ended, and has not yet been waited for, can still be
    // joined: a shell starts the commands of a pipeline one after another, and the first may
    // be done before the second is started.
    CHECK(posix_spawnattr_setpgroup(&attr, 0) == 0);
    a = start("exit", &attr, NULL);
    usleep(100000);
    CHECK(posix_spawnattr_setpgroup(&attr, a) == 0);
    b = start("sleep", &attr, NULL);
    CHECK(getpgid(b) == a);
    CHECK(kill(-a, SIGTERM) == 0);
    for (int i = 0; i < 2; i++) {
        pid_t got = waitpid(-a, &status, 0);

        CHECK((got == a && WIFEXITED(status)) || (got == b && WIFSIGNALED(status)));
    }

    // a group that is not there cannot be joined
    char *argv[] = { "signals", "sleep", NULL };
    pid_t pid;
    CHECK(posix_spawnattr_setpgroup(&attr, 29999) == 0);
    CHECK(posix_spawn(&pid, "/bin/signals", NULL, &attr, argv, environ) == EPERM);
    posix_spawnattr_destroy(&attr);

    // setpgid() moves a child, or the caller
    a = start("sleep", NULL, NULL);
    CHECK(getpgid(a) == group);
    CHECK(setpgid(a, a) == 0 && getpgid(a) == a);
    CHECK(setpgid(a, 29999) == -1 && errno == EPERM);
    CHECK(setpgid(30000, 0) == -1 && errno == ESRCH);
    CHECK(setpgid(a, group) == 0 && getpgid(a) == group);
    kill(a, SIGKILL);
    status_of(a, 0);
}

static void test_inheritance(void)
{
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    sigset_t set;
    char text[64];
    int fds[2], status;

    // what is ignored or blocked stays so in a new program; a handler does not
    signal(SIGUSR1, SIG_IGN);
    install(SIGUSR2, count, 0);
    sigemptyset(&set);
    sigaddset(&set, SIGHUP);
    sigprocmask(SIG_BLOCK, &set, NULL);

    for (int pass = 0; pass < 2; pass++) {
        CHECK(pipe(fds) == 0);
        CHECK(posix_spawn_file_actions_init(&actions) == 0);
        CHECK(posix_spawn_file_actions_adddup2(&actions, fds[1], 1) == 0);
        CHECK(posix_spawn_file_actions_addclose(&actions, fds[0]) == 0);
        CHECK(posix_spawnattr_init(&attr) == 0);
        if (pass == 1) {
            // the second time, the new program is given a mask and has the ignored one put back
            sigemptyset(&set);
            sigaddset(&set, SIGTERM);
            sigaddset(&set, SIGKILL);
            CHECK(posix_spawnattr_setsigmask(&attr, &set) == 0);
            sigemptyset(&set);
            sigaddset(&set, SIGUSR1);
            CHECK(posix_spawnattr_setsigdefault(&attr, &set) == 0);
            CHECK(posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF) == 0);
        }
        pid_t pid = start("state", &attr, &actions);
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
        close(fds[1]);

        ssize_t got = read(fds[0], text, sizeof text - 1);
        text[got > 0 ? got : 0] = 0;
        close(fds[0]);
        status = status_of(pid, 0);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        if (pass == 0)
            CHECK(strcmp(text, "blocked 00000002 usr1 ignored usr2 default\n") == 0);
        else
            CHECK(strcmp(text, "blocked 00008000 usr1 default usr2 default\n") == 0);
    }

    sigemptyset(&set);
    sigaddset(&set, SIGHUP);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
}

static sigjmp_buf escape;

static void leave(int sig)
{
    last = sig;
    siglongjmp(escape, 1);
}

static void test_faults(void)
{
    volatile int zero = 0;
    sigset_t now;

    // a program can handle its own faults, which it must not simply return from
    // which of the first two an address with nothing at it gives depends on whether memory
    // protection or the bus is what refuses it
    install(SIGSEGV, leave, 0);
    install(SIGBUS, leave, 0);
    install(SIGILL, leave, 0);
    install(SIGFPE, leave, 0);
    last = 0;
    if (!sigsetjmp(escape, 1))
        *(volatile int *)0x30000000 = 1;
    CHECK(last == SIGSEGV || last == SIGBUS);
    last = 0;
    if (!sigsetjmp(escape, 1))
        __asm volatile("udf #1");
    CHECK(last == SIGILL);
    last = 0;
    if (!sigsetjmp(escape, 1))
        zero = 10 / zero;
    CHECK(last == SIGFPE);
    // leaving that way put the mask back, so each can be handled again
    CHECK(sigprocmask(SIG_BLOCK, NULL, &now) == 0 && now == 0);
    last = 0;
    if (!sigsetjmp(escape, 1))
        *(volatile int *)0x30000000 = 1;
    CHECK(last == SIGSEGV || last == SIGBUS);
    signal(SIGSEGV, SIG_DFL);
    signal(SIGBUS, SIG_DFL);
    signal(SIGILL, SIG_DFL);
    signal(SIGFPE, SIG_DFL);

    // a return from a handler that the kernel did not start ends the process and nothing else
    static const char *const modes[] = { "bad-return", "forge" };
    for (unsigned i = 0; i < 2; i++) {
        pid_t pid = start(modes[i], NULL, NULL);
        int status = status_of(pid, 0);

        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    }
}

static volatile sig_atomic_t ticked;
static volatile float handler_float;

static void tick(int sig)
{
    volatile float f = 1.5f;

    (void)sig;
    // floating-point work of its own, which must not show in the code it interrupted
    for (int i = 0; i < 8; i++)
        f = f * 1.25f + 0.5f;
    handler_float = f;
    ticked++;
}

// Arithmetic with many values in play at once, so that every register is in use when the
// alarm goes off in the middle of it.
static uint32_t churn(uint32_t rounds, float *sum_out)
{
    uint32_t a = 1, b = 2, c = 3, d = 5, e = 7, f = 11, g = 13, h = 17;
    float s = 0.0f, t = 1.0f, u = 0.5f, v = 0.25f;

    for (uint32_t i = 0; i < rounds; i++) {
        a += b ^ i;
        b = (b << 1 | b >> 31) + c;
        c ^= d + a;
        d += e * 3;
        e = (e >> 3 | e << 29) ^ f;
        f += g + i;
        g ^= h * 5;
        h += a;
        s += t * 0.001f;
        t += u;
        u = u * 0.999f + v;
        v += 0.0001f;
    }
    *sum_out = s + t + u + v;
    return a ^ b ^ c ^ d ^ e ^ f ^ g ^ h;
}

static void test_interrupted_code(void)
{
    float quiet_sum, sum;
    uint32_t rounds = 20000, quiet, noisy = 0;

    // long enough for an alarm to land in it, which no system call is there to notice
    quiet = churn(rounds, &quiet_sum);
    install(SIGALRM, tick, 0);
    ticked = 0;
    for (int tries = 0; tries < 200 && !ticked; tries++) {
        alarm(1);
        while (!ticked) {
            noisy = churn(rounds, &sum);
            if (noisy != quiet || sum != quiet_sum)
                break;
        }
        alarm(0);
        CHECK(noisy == quiet && sum == quiet_sum);
    }
    CHECK(ticked == 1 && handler_float > 1.5f);
    signal(SIGALRM, SIG_DFL);
}

// Waits for the alarm with something else in r9, through which the handler has to find its variables.
static void test_borrowed_r9(void)
{
    uint32_t held;

    install(SIGALRM, tick, 0);
    ticked = 0;
    alarm(1);
    __asm volatile("mov r3, r9\n"
                   "mov r9, #4\n"
                   "1: ldr %0, [%1]\n"
                   "cmp %0, #0\n"
                   "beq 1b\n"
                   "mov %0, r9\n"
                   "mov r9, r3"
                   : "=&r"(held)
                   : "r"(&ticked)
                   : "r3", "cc", "memory");
    CHECK(held == 4 && ticked == 1);
    signal(SIGALRM, SIG_DFL);
}

static int child(const char *mode)
{
    if (strcmp(mode, "sleep") == 0) {
        sleep(60);
        return 3;
    }
    if (strcmp(mode, "exit") == 0)
        return 0;
    if (strcmp(mode, "spin") == 0) {
        for (volatile unsigned i = 0;; i++)
            ;
    }
    if (strcmp(mode, "alarm") == 0) {
        alarm(1);
        sleep(60);
        return 3;
    }
    if (strcmp(mode, "state") == 0) {
        struct sigaction usr1, usr2;
        sigset_t blocked;

        sigprocmask(SIG_BLOCK, NULL, &blocked);
        sigaction(SIGUSR1, NULL, &usr1);
        sigaction(SIGUSR2, NULL, &usr2);
        printf("blocked %08lx usr1 %s usr2 %s\n", (unsigned long)blocked,
               usr1.sa_handler == SIG_IGN ? "ignored" : usr1.sa_handler == SIG_DFL ? "default" : "handled",
               usr2.sa_handler == SIG_IGN ? "ignored" : usr2.sa_handler == SIG_DFL ? "default" : "handled");
        return 0;
    }
    if (strcmp(mode, "bad-return") == 0) {
        __sigreturn();
        return 3;
    }
    if (strcmp(mode, "forge") == 0) {
        // what the kernel leaves above a handler's frame, saying that the code to go back to
        // has its registers stored in the kernel's own memory
        static uint32_t record[8] __attribute__((aligned(8))) = { 0x53494752, 0x20000100, 0, 0xfffffffd };

        __asm volatile("mov sp, %0\n mov r12, %1\n svc 0" : : "r"(record), "r"(SYS_sigreturn));
        return 3;
    }
    return 2;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1)
        return child(argv[1]);

    test_handler();
    test_names();
    test_nesting();
    test_kill();
    test_interrupted_calls();
    test_suspend();
    test_children();
    test_groups();
    test_inheritance();
    test_faults();
    test_interrupted_code();
    test_borrowed_r9();
    if (failures)
        printf("signals: %d failures\n", failures);
    return failures ? 1 : 0;
}
