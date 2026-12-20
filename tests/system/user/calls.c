// The parts of the C library that start a shell, which the tests of single programs have no
// shell to try with: system(), popen() and pclose(). And what the library runs before main()
// and after it, which shows in what this prints last.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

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

int main(void)
{
    char line[64] = "";
    int status;

    CHECK(constructed);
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
