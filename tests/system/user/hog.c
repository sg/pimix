// Takes all there is of one thing, says how much it got and what stopped it, and gives it
// back: the tests then see whether the system is as it was before.

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

// More than the program's own memory, which the C library must refuse and not fault on.
static int heap(void)
{
    struct chunk {
        struct chunk *next;
        char fill[1020];
    } *all = NULL, *c;
    unsigned kb = 0;

    while ((c = malloc(sizeof *c)) != NULL) {
        memset(c->fill, 0x55, sizeof c->fill);
        c->next = all;
        all = c;
        kb++;
    }
    printf("heap: %s after %s\n", strerror(errno), kb > 16 && kb < 8192 ? "some memory" : "an unlikely amount");
    while (all) {
        c = all->next;
        free(all);
        all = c;
    }
    return 0;
}

// Processes until no more can be started.
static int processes(void)
{
    static pid_t pids[512];
    char *arguments[] = { "sleep", "100000", NULL };
    unsigned n = 0;
    int err = 0;

    while (n < 512 && !(err = posix_spawn(&pids[n], "/bin/sleep", NULL, NULL, arguments, environ)))
        n++;
    printf("processes: %s after %s\n", err ? strerror(err) : "no end", n > 8 ? "some processes" : "too few");
    for (unsigned i = 0; i < n; i++)
        kill(pids[i], SIGKILL);
    for (unsigned i = 0; i < n; i++)
        waitpid(pids[i], NULL, 0);
    return 0;
}

// Open files until the process may have no more, then the kernel's own memory through sockets.
static int files(void)
{
    int fds[2], count = 0, sockets = 0, s;

    while (pipe(fds) == 0)
        count += 2;
    printf("files: %s after %s\n", strerror(errno), count >= 16 ? "some pipes" : "too few");
    for (int fd = 3; fd < 3 + count; fd++)
        close(fd);
    while ((s = socket(AF_INET, SOCK_STREAM, 0)) >= 0)
        sockets++;
    printf("sockets: %s after %s\n", strerror(errno), sockets >= 4 ? "some sockets" : "too few");
    for (int fd = 3; fd < 3 + sockets; fd++)
        close(fd);
    return 0;
}

// A file in memory that grows until there is no memory left for it.
static int file(void)
{
    static char block[4096];
    int fd = open("/tmp/hog", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    unsigned kb = 0;

    if (fd < 0) {
        perror("/tmp/hog");
        return 1;
    }
    memset(block, 0xaa, sizeof block);
    while (write(fd, block, sizeof block) == (ssize_t)sizeof block)
        kb += 4;
    printf("file: %s after %s\n", strerror(errno), kb > 1024 ? "megabytes" : "too little");
    close(fd);
    unlink("/tmp/hog");
    return 0;
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";

    if (!strcmp(what, "heap"))
        return heap();
    if (!strcmp(what, "processes"))
        return processes();
    if (!strcmp(what, "files"))
        return files();
    if (!strcmp(what, "file"))
        return file();
    fprintf(stderr, "usage: hog heap | processes | files | file\n");
    return 2;
}
