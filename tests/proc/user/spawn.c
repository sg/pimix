// Starting programs from programs: posix_spawn() with and without changes to the new
// process's files, pipelines, scripts, execve(), vfork(), waiting and writing to a pipe
// that nothing reads.
//
//   spawn         runs the tests
//   spawn exec    turns into /bin/hello, for the tests to start

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/times.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static int failures;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            failures++;                                                               \
            printf("FAIL spawn: %s (line %d, errno %d)\n", #cond, __LINE__, errno);   \
        }                                                                             \
    } while (0)

static char output[4096];

// Runs a program with its standard output, and its input if input is not NULL, connected to
// this process by pipes; what it printed goes to output and its status is returned.
static int run(const char *path, char *const argv[], char *const envp[], const char *input)
{
    posix_spawn_file_actions_t actions;
    int out[2], in[2] = { -1, -1 }, status = -1;
    size_t got = 0;
    pid_t pid;

    CHECK(pipe(out) == 0);
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&actions, out[1], 1) == 0);
    CHECK(posix_spawn_file_actions_addclose(&actions, out[0]) == 0);
    CHECK(posix_spawn_file_actions_addclose(&actions, out[1]) == 0);
    if (input) {
        CHECK(pipe(in) == 0);
        CHECK(posix_spawn_file_actions_adddup2(&actions, in[0], 0) == 0);
        CHECK(posix_spawn_file_actions_addclose(&actions, in[0]) == 0);
        CHECK(posix_spawn_file_actions_addclose(&actions, in[1]) == 0);
    }

    int err = posix_spawn(&pid, path, &actions, NULL, argv, envp);
    posix_spawn_file_actions_destroy(&actions);
    close(out[1]);
    if (input) {
        close(in[0]);
        if (!err)
            CHECK(write(in[1], input, strlen(input)) == (ssize_t)strlen(input));
        close(in[1]);
    }
    output[0] = 0;
    if (err) {
        close(out[0]);
        return -err;
    }
    for (;;) {
        ssize_t n = read(out[0], output + got, sizeof output - 1 - got);

        if (n <= 0)
            break;
        got += (size_t)n;
    }
    output[got] = 0;
    close(out[0]);
    CHECK(waitpid(pid, &status, 0) == pid);
    return status;
}

static int is(const char *expected)
{
    if (strcmp(output, expected) != 0)
        printf("     got \"%s\", expected \"%s\"\n", output, expected);
    return strcmp(output, expected) == 0;
}

static void test_spawn(void)
{
    char *show[] = { "show", "one", "two words", "", NULL };
    char *env_argv[] = { "show", "env", "WHO", NULL };
    char *env[] = { "WHO=pimix", "OTHER=x", NULL };
    char *fds_argv[] = { "show", "fds", NULL };
    char *cat[] = { "show", "cat", NULL };
    char *hello[] = { "hello", NULL };
    int status;
    pid_t pid;

    CHECK(run("/bin/show", show, environ, NULL) == 0 && is("show|one|two words|\n"));
    CHECK(run("/bin/show", env_argv, env, NULL) == 0 && is("pimix\n"));
    CHECK(run("/bin/show", env_argv, environ, NULL) == 0 && is("(not set)\n"));
    CHECK(run("/bin/show", cat, environ, "sent down one pipe and back up another\n") == 0);
    CHECK(is("sent down one pipe and back up another\n"));
    CHECK(run("/bin/show", cat, environ, "") == 0 && is(""));
    // the new process has the files that the actions left it and no others
    CHECK(run("/bin/show", fds_argv, environ, NULL) == 0 && is("0 1 2 \n"));

    // its status comes back whole
    CHECK(run("/bin/hello", hello, environ, NULL) == (3 << 8) && strncmp(output, "hello: pid ", 11) == 0);
    CHECK(WIFEXITED(3 << 8) && WEXITSTATUS(3 << 8) == 3);

    // a file that starts with #! is run by the program that line gives
    char *script[] = { "script", "x", "y", NULL };
    CHECK(run("/bin/script", script, environ, NULL) == 0 && is("/bin/show|from-script|/bin/script|x|y\n"));
    CHECK(run("/bin/script2", script, environ, NULL) == 0 && is("/bin/show|/bin/script2|x|y\n"));

    // what cannot be started says why
    CHECK(run("/bin/nothing", show, environ, NULL) == -ENOENT);
    CHECK(run("/bin", show, environ, NULL) == -EISDIR);
    CHECK(run("/etc/data", show, environ, NULL) == -EACCES);
    CHECK(run("/bin/notprogram", show, environ, NULL) == -ENOEXEC);
    CHECK(run("/bin/badscript", show, environ, NULL) == -ENOENT);
    CHECK(run("/bin/script/x", show, environ, NULL) == -ENOTDIR);
    CHECK(posix_spawn(&pid, "/bin/show", NULL, NULL, NULL, NULL) == 0 && waitpid(pid, &status, 0) == pid);

    // by name, through the directories in PATH
    CHECK(setenv("PATH", "/nowhere:/etc:/bin", 1) == 0);
    CHECK(posix_spawnp(&pid, "hello", NULL, NULL, hello, environ) == 0);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 3);
    CHECK(posix_spawnp(&pid, "nothing", NULL, NULL, hello, environ) == ENOENT);
    CHECK(posix_spawnp(&pid, "data", NULL, NULL, hello, environ) == EACCES);
    CHECK(posix_spawnp(&pid, "/bin/hello", NULL, NULL, hello, environ) == 0 && waitpid(pid, &status, 0) == pid);
}

static void test_files(void)
{
    posix_spawn_file_actions_t actions;
    char *show[] = { "show", "to", "a file", NULL };
    char *fds_argv[] = { "show", "fds", NULL };
    char name[40], buf[64];
    int status, fds[2];
    pid_t pid;

    // output sent to a file that the new process opens itself
    snprintf(name, sizeof name, "/tmp/spawn.%d", (int)getpid());
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_addopen(&actions, 1, name, O_WRONLY | O_CREAT | O_TRUNC, 0644) == 0);
    CHECK(posix_spawn(&pid, "/bin/show", &actions, NULL, show, environ) == 0);
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    int fd = open(name, O_RDONLY);
    CHECK(read(fd, buf, sizeof buf) == 15 && memcmp(buf, "show|to|a file\n", 15) == 0);
    close(fd);
    // and appended to on a second run
    CHECK(posix_spawn_file_actions_destroy(&actions) == 0 && posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_addopen(&actions, 1, name, O_WRONLY | O_APPEND, 0) == 0);
    CHECK(posix_spawn(&pid, "/bin/show", &actions, NULL, show, environ) == 0);
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    struct stat st;
    CHECK(stat(name, &st) == 0 && st.st_size == 30 && unlink(name) == 0);
    posix_spawn_file_actions_destroy(&actions);

    // an action that fails ends the new process before its program starts
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_addopen(&actions, 0, "/nowhere/input", O_RDONLY, 0) == 0);
    CHECK(posix_spawn(&pid, "/bin/show", &actions, NULL, show, environ) == 0);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 127);
    posix_spawn_file_actions_destroy(&actions);
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&actions, 29, 1) == 0);
    CHECK(posix_spawn(&pid, "/bin/show", &actions, NULL, show, environ) == 0);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 127);
    posix_spawn_file_actions_destroy(&actions);

    // descriptors marked to be closed are not passed on, except as copies the actions make
    CHECK(pipe(fds) == 0 && fcntl(fds[0], F_SETFD, FD_CLOEXEC) == 0 && fcntl(fds[1], F_SETFD, FD_CLOEXEC) == 0);
    int extra = open("/dev/null", O_RDONLY | O_CLOEXEC), kept = open("/dev/null", O_RDONLY);
    CHECK(extra >= 0 && kept >= 0);
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&actions, fds[1], 1) == 0);
    CHECK(posix_spawn(&pid, "/bin/show", &actions, NULL, fds_argv, environ) == 0);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    ssize_t n = read(fds[0], buf, sizeof buf - 1);
    buf[n > 0 ? n : 0] = 0;
    char expected[32];
    snprintf(expected, sizeof expected, "0 1 2 %d \n", kept);
    CHECK(strcmp(buf, expected) == 0);
    CHECK(read(fds[0], buf, 1) == 0 && waitpid(pid, &status, 0) == pid && status == 0);
    close(fds[0]);
    close(extra);
    close(kept);
}

// Three processes in a row with more passing between them than the pipes hold, so that each
// has to wait for the next.
static void test_pipeline(void)
{
    posix_spawn_file_actions_t actions;
    char *count[] = { "show", "count", "1500", NULL };
    char *cat[] = { "show", "cat", NULL };
    int first[2], second[2], status;
    pid_t producer, filter;

    CHECK(pipe(first) == 0 && pipe(second) == 0);
    for (int i = 0; i < 2; i++) {
        fcntl(first[i], F_SETFD, FD_CLOEXEC);
        fcntl(second[i], F_SETFD, FD_CLOEXEC);
    }
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&actions, first[1], 1) == 0);
    CHECK(posix_spawn(&producer, "/bin/show", &actions, NULL, count, environ) == 0);
    posix_spawn_file_actions_destroy(&actions);
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&actions, first[0], 0) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&actions, second[1], 1) == 0);
    CHECK(posix_spawn(&filter, "/bin/show", &actions, NULL, cat, environ) == 0);
    posix_spawn_file_actions_destroy(&actions);
    close(first[0]);
    close(first[1]);
    close(second[1]);

    FILE *f = fdopen(second[0], "r");
    char line[64], expected[64];
    int lines = 0;
    while (f && fgets(line, sizeof line, f)) {
        snprintf(expected, sizeof expected, "line %d of the count\n", lines);
        if (strcmp(line, expected) != 0)
            break;
        lines++;
    }
    CHECK(lines == 1500);
    if (f)
        fclose(f);
    CHECK(waitpid(producer, &status, 0) == producer && status == 0);
    CHECK(waitpid(filter, &status, 0) == filter && status == 0);
}

static void test_waiting(void)
{
    char *sleeper[] = { "show", "sleep", "60", NULL };
    char *quick[] = { "show", "sleep", "0", NULL };
    char *exec_argv[] = { "spawn", "exec", NULL };
    int status = -1;
    pid_t a, b, c;

    CHECK(waitpid(-1, &status, 0) == -1 && errno == ECHILD);
    CHECK(posix_spawn(&a, "/bin/show", NULL, NULL, sleeper, environ) == 0);
    CHECK(waitpid(a, &status, WNOHANG) == 0);
    CHECK(waitpid(a + 1000, &status, 0) == -1 && errno == ECHILD);
    CHECK(waitpid(a, &status, 0) == a && WIFEXITED(status) && WEXITSTATUS(status) == 7);
    CHECK(waitpid(a, &status, 0) == -1 && errno == ECHILD);

    // any child, in the order they end
    CHECK(posix_spawn(&a, "/bin/show", NULL, NULL, sleeper, environ) == 0);
    CHECK(posix_spawn(&b, "/bin/show", NULL, NULL, quick, environ) == 0);
    CHECK(wait(&status) == b && wait(&status) == a && wait(&status) == -1);

    // a program that becomes another keeps its process, and its parent sees how the other ends
    CHECK(run("/bin/spawn", exec_argv, environ, NULL) == (3 << 8));
    CHECK(strncmp(output, "hello: pid ", 11) == 0 && strstr(output, "called renamed"));
    CHECK(posix_spawn(&c, "/bin/spawn", NULL, NULL, exec_argv, environ) == 0 && waitpid(c, &status, 0) == c);
}

static int shared;

// A child made by vfork() runs in this process's memory and on its stack until it runs
// another program or ends, and this process does not run until then.
static void test_vfork(void)
{
    char *show[] = { "show", "from", "a child", NULL };
    volatile int local = 1;
    volatile double number = 1.5;
    int fds[2], status = -1;
    char buf[64];
    pid_t self = getpid(), pid;

    // the child ends without running anything; what it changed in memory stays changed
    shared = 1;
    pid = vfork();
    if (pid == 0) {
        shared = getppid() == self && getpid() != self ? 2 : -1;
        local = 2;
        _exit(42);
    }
    CHECK(pid > 0 && shared == 2 && local == 2 && number == 1.5);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 42);

    // the child changes its own files, which are not the parent's, and runs a program
    CHECK(pipe(fds) == 0);
    number *= 3;
    pid = vfork();
    if (pid == 0) {
        dup2(fds[1], 1);
        close(fds[0]);
        close(fds[1]);
        execve("/bin/show", show, environ);
        _exit(127);
    }
    CHECK(pid > 0 && number == 4.5 && close(fds[1]) == 0);
    ssize_t got = read(fds[0], buf, sizeof buf - 1);
    CHECK(got > 0);
    buf[got > 0 ? got : 0] = 0;
    CHECK(strcmp(buf, "show|from|a child\n") == 0 && read(fds[0], buf, sizeof buf) == 0 && close(fds[0]) == 0);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(fcntl(1, F_GETFD) >= 0);

    // a program that cannot be run leaves the child running, to say so with its status
    pid = vfork();
    if (pid == 0) {
        execve("/bin/nothing", show, environ);
        _exit(errno == ENOENT ? 126 : 125);
    }
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 126);

    // memory the child took for its heap is the parent's heap too
    void *before = sbrk(0);
    pid = vfork();
    if (pid == 0) {
        void *block = malloc(20000);

        memset(block, 0x5a, 20000);
        _exit(block ? 0 : 1);
    }
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0 && sbrk(0) >= before);
    void *block = malloc(30000);
    CHECK(block != NULL);
    memset(block, 0xa5, 30000);
    free(block);

    // a child killed for what it did gives the memory back all the same
    pid = vfork();
    if (pid == 0) {
        *(volatile int *)0x30000000 = 1;
        _exit(0);
    }
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFSIGNALED(status));

    // many in a row, each waited for, leave nothing behind
    for (volatile int i = 0; i < 20; i++) {
        pid = vfork();
        if (pid == 0)
            _exit(i);
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == i);
    }
    CHECK(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
}

// The time a process has run, and that of the children it has waited for.
static void test_times(void)
{
    char *busy[] = { "show", "spin", "50", NULL };
    struct tms before, after;
    int status = -1;
    pid_t pid;

    CHECK(sysconf(_SC_CLK_TCK) == 100 && sysconf(_SC_OPEN_MAX) == 32 && sysconf(_SC_PAGESIZE) == 4096);
    clock_t start = times(&before);
    CHECK(start != (clock_t)-1 && before.tms_stime == 0);
    CHECK(posix_spawn(&pid, "/bin/show", NULL, NULL, busy, environ) == 0);
    // nothing of a child's is counted before it has been waited for
    usleep(150000);
    CHECK(times(&after) != (clock_t)-1 && after.tms_cutime == before.tms_cutime);
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    clock_t end = times(&after);
    CHECK(end - start >= 15 && after.tms_cutime - before.tms_cutime >= 4 && after.tms_cutime - before.tms_cutime <= 7);
    CHECK(after.tms_utime >= before.tms_utime && clock() / (CLOCKS_PER_SEC / 100) >= after.tms_utime);
}

// Starts a program that writes more than a pipe holds to one that nothing reads, and returns
// how it ended.
static int write_to_nothing(void)
{
    posix_spawn_file_actions_t actions;
    char *count[] = { "show", "count", "2000", NULL };
    int fds[2], status = -1;
    pid_t pid;

    CHECK(pipe(fds) == 0);
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    CHECK(posix_spawn_file_actions_init(&actions) == 0);
    CHECK(posix_spawn_file_actions_adddup2(&actions, fds[1], 1) == 0);
    CHECK(posix_spawn(&pid, "/bin/show", &actions, NULL, count, environ) == 0);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    close(fds[0]);
    CHECK(waitpid(pid, &status, 0) == pid);
    return status;
}

static void test_broken_pipe(void)
{
    struct sigaction act = { .sa_handler = SIG_IGN }, old;
    int fds[2], status;

    status = write_to_nothing();
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGPIPE);

    // ignoring the signal turns it into an error, for this program and those it starts
    CHECK(signal(SIGPIPE, SIG_IGN) == SIG_DFL);
    status = write_to_nothing();
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(pipe(fds) == 0);
    close(fds[0]);
    errno = 0;
    CHECK(write(fds[1], "x", 1) == -1 && errno == EPIPE);
    close(fds[1]);
    CHECK(sigaction(SIGPIPE, NULL, &old) == 0 && old.sa_handler == SIG_IGN);
    CHECK(signal(SIGPIPE, SIG_DFL) == SIG_IGN);
    CHECK(sigaction(SIGPIPE, NULL, &old) == 0 && old.sa_handler == SIG_DFL);
    status = write_to_nothing();
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGPIPE);

    errno = 0;
    CHECK(sigaction(0, &act, NULL) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(sigaction(NSIG, &act, NULL) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(sigaction(SIGKILL, &act, NULL) == -1 && errno == EINVAL);
}

// Starts this program with so many bytes for heap and stack; returns how many KB of them it
// found, or -1 if it did not start or was stopped.
static int room_given(size_t memory)
{
    char *args[] = { "spawn", "room", NULL };
    posix_spawnattr_t attr;
    int status = -1;
    pid_t pid;

    CHECK(posix_spawnattr_init(&attr) == 0 && posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETMEMORY_NP) == 0);
    CHECK(posix_spawnattr_setmemory_np(&attr, memory) == 0);
    if (posix_spawn(&pid, "/bin/spawn", NULL, &attr, args, environ) != 0 || waitpid(pid, &status, 0) != pid)
        status = -1;
    posix_spawnattr_destroy(&attr);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void test_memory(void)
{
    int little = room_given(16 * 1024), more = room_given(40 * 1024);

    // blocks are given in whole pages of 4 KB
    CHECK(little >= 15 && little <= 20);
    CHECK(more >= 39 && more <= 44);
    CHECK(room_given(1u << 30) == -1);
    // too little to run in, which is the program's own trouble and nobody else's
    room_given(1);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "room") == 0)
        return (int)(((char *)&argc - (char *)sbrk(0)) / 1024);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && strcmp(argv[1], "exec") == 0) {
        char *hello[] = { "renamed", NULL };

        // one that fails leaves the program running
        if (execve("/bin/nothing", hello, environ) != -1 || errno != ENOENT)
            return 50;
        if (execve("/etc/data", hello, environ) != -1 || errno != EACCES)
            return 51;
        // a descriptor marked for it is closed when the new program starts
        int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return 52;
        execve("/bin/hello", hello, environ);
        return 53;
    }

    test_spawn();
    test_files();
    test_pipeline();
    test_waiting();
    test_vfork();
    test_times();
    test_broken_pipe();
    test_memory();
    printf("spawn: %d failures\n", failures);
    return failures != 0;
}
