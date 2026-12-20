// A helper for the other test programs to start: it shows what a new process was given.
//
//   show args...    prints its arguments, argv[0] included, with | between them
//   show cat        copies its input to its output
//   show count N    prints N numbered lines
//   show env NAME   prints the value of an environment variable
//   show fds        prints which descriptors below 16 are open
//   show sleep MS   sleeps, then ends with status 7
//   show spin MS    keeps the processor busy for that long

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";

    if (strcmp(what, "cat") == 0) {
        char buf[300];
        ssize_t n;

        while ((n = read(0, buf, sizeof buf)) > 0)
            for (ssize_t done = 0; done < n;) {
                ssize_t put = write(1, buf + done, (size_t)(n - done));

                if (put <= 0)
                    return 2;
                done += put;
            }
        return n < 0 ? 2 : 0;
    }
    if (strcmp(what, "count") == 0) {
        for (int i = 0; i < atoi(argv[2]); i++)
            printf("line %d of the count\n", i);
        return 0;
    }
    if (strcmp(what, "spin") == 0) {
        struct timespec start, now;

        clock_gettime(CLOCK_MONOTONIC, &start);
        do
            clock_gettime(CLOCK_MONOTONIC, &now);
        while ((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000 < atoi(argv[2]));
        return 0;
    }
    if (strcmp(what, "env") == 0) {
        const char *value = getenv(argv[2]);

        printf("%s\n", value ? value : "(not set)");
        return 0;
    }
    if (strcmp(what, "fds") == 0) {
        for (int fd = 0; fd < 16; fd++)
            if (fcntl(fd, F_GETFD) >= 0)
                printf("%d ", fd);
        printf("\n");
        return 0;
    }
    if (strcmp(what, "sleep") == 0) {
        usleep((useconds_t)atoi(argv[2]) * 1000);
        return 7;
    }
    for (int i = 0; i < argc; i++)
        printf("%s%s", i ? "|" : "", argv[i]);
    printf("\n");
    return 0;
}
