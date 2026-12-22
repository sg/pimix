// The parts of the C library that start a shell, which the tests of single programs have no
// shell to try with: system(), popen() and pclose(). And what the library runs before main()
// and after it, which shows in what this prints last.

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static int constructed;

__attribute__((constructor)) static void construct(void)
{
    constructed = 1;
}

static void leave_first(void)
{
    printf("left first\n");
}

static void leave_second(void)
{
    printf("left second\n");
}

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            failures++;                                                               \
            printf("FAIL calls: %s (line %d, errno %d)\n", #cond, __LINE__, errno);   \
        }                                                                             \
    } while (0)

// Run as the leader of a session of its own: a terminal it opens becomes the session's, unless
// it is opened so as not to.
static int leader(void)
{
    int master = posix_openpt(O_RDWR | O_NOCTTY);

    CHECK(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    int fd = open(ptsname(master), O_RDWR | O_NOCTTY);
    CHECK(fd >= 0 && !(fcntl(fd, F_GETFL) & O_NOCTTY));
    CHECK(open("/dev/tty", O_RDWR) < 0);
    fd = open(ptsname(master), O_RDWR);
    CHECK(fd >= 0 && open("/dev/tty", O_RDWR) >= 0);
    return failures != 0;
}

static int run_leader(const char *self)
{
    char *argv[] = { (char *)self, "leader", NULL };
    posix_spawnattr_t attr;
    pid_t pid;
    int status = -1;

    CHECK(posix_spawnattr_init(&attr) == 0 && posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID) == 0);
    CHECK(posix_spawn(&pid, self, NULL, &attr, argv, NULL) == 0 && waitpid(pid, &status, 0) == pid);
    posix_spawnattr_destroy(&attr);
    return status;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "leader") == 0)
        return leader();

    char line[64] = "";
    int status;

    CHECK(constructed);
    CHECK(run_leader("/bin/calls") == 0);
    // what is given to atexit() is called at the end, the last given first
    CHECK(atexit(leave_first) == 0 && atexit(leave_second) == 0);

    CHECK(system(NULL) != 0);
    status = system("exit 5");
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 5);
    status = system("echo one two | wc -w > /tmp/calls.out");
    CHECK(status == 0);

    FILE *f = fopen("/tmp/calls.out", "r");
    CHECK(f && fgets(line, sizeof line, f) && atoi(line) == 2);
    if (f)
        fclose(f);
    remove("/tmp/calls.out");

    // two at once, read in the other order from the one they were started in
    FILE *first = popen("echo from the first; exit 3", "r");
    FILE *second = popen("echo from the second", "r");
    CHECK(first && second);
    if (first && second) {
        CHECK(fgets(line, sizeof line, second) && strcmp(line, "from the second\n") == 0);
        CHECK(fgets(line, sizeof line, first) && strcmp(line, "from the first\n") == 0);
        CHECK(!fgets(line, sizeof line, first));
        status = pclose(first);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 3);
        CHECK(pclose(second) == 0);
    }

    fflush(stdout);
    f = popen("tr a-z A-Z", "w");
    CHECK(f != NULL);
    if (f) {
        fputs("written to a command\n", f);
        CHECK(pclose(f) == 0);
    }

    errno = 0;
    CHECK(popen("true", "x") == NULL && errno == EINVAL);
    errno = 0;
    CHECK(pclose(stdout) == -1 && errno == ECHILD);
    printf("calls: %d failures\n", failures);
    return failures != 0;
}
