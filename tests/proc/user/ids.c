// The three users and groups a process has: what root and others may set them to, and what a
// new program is left with.
//
//   ids          runs the tests, as root
//   ids back     exits with 1 if it can act as root again

#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static int failures;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            failures++;                                                           \
            printf("FAIL ids: %s (line %d, errno %d)\n", #cond, __LINE__, errno); \
        }                                                                         \
    } while (0)

static int is_refused(int result)
{
    return result == -1 && errno == EPERM;
}

int main(int argc, char **argv)
{
    char *back[] = { "ids", "back", NULL };
    int status = -1;
    pid_t pid;

    if (argc > 1 && !strcmp(argv[1], "back"))
        return seteuid(0) == 0 || setuid(0) == 0;

    // acting as somebody else for a while, which root can end
    CHECK(setegid(200) == 0 && seteuid(100) == 0);
    CHECK(getuid() == 0 && geteuid() == 100 && getgid() == 0 && getegid() == 200);
    CHECK(is_refused(seteuid(101)) && is_refused(setegid(201)));
    CHECK(seteuid(0) == 0 && setegid(0) == 0);
    CHECK(geteuid() == 0 && getegid() == 0);

    // with only the saved id left to go back by, a new program must not inherit the way back
    CHECK(setresuid(100, 100, 0) == 0);
    CHECK(posix_spawn(&pid, "/bin/ids", NULL, NULL, back, environ) == 0);
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    CHECK(seteuid(0) == 0 && getuid() == 100);

    CHECK(setresuid(0, 0, 0) == 0);
    CHECK(setresgid(200, 200, 200) == 0 && setuid(100) == 0);
    CHECK(is_refused(seteuid(0)) && is_refused(setuid(0)) && is_refused(setresuid(-1, -1, 0)));
    CHECK(is_refused(setegid(0)) && is_refused(setresgid(0, -1, -1)));
    CHECK(getuid() == 100 && geteuid() == 100 && getgid() == 200 && getegid() == 200);

    printf("ids: %d failures\n", failures);
    return failures != 0;
}
