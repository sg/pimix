// wget: fetches a file from a web server, for https through the program tls.

#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/wait.h>

#include "netutil.h"

#define REDIRECTS 5
// the longest address that is taken: those that GitHub sends on to for a file have 1000 characters
#define ADDRESS 2000
// files from this size on have it shown how much of them has come
#define LARGE (1024 * 1024)

// what tls exits with when the server ended the connection without the mark that it was whole
#define UNMARKED_END 3

extern char **environ;

static int quiet, unchecked;

struct address {
    int secure;
    char *host, *port, *path;
};

static int usage(void)
{
    fprintf(stderr, "usage: wget [-q] [-O FILE] [--no-check-certificate] URL\n"
                    "URL is http://HOST[:PORT]/PATH, or the same with https; -O - writes to the standard output\n");
    return 2;
}

// Splits a URL in place; 0, or -1 after saying why it cannot be fetched.
static int split(char *url, struct address *a)
{
    static char root[] = "/", http[] = "80", https[] = "443";
    char *slash, *colon;

    a->secure = !strncasecmp(url, "https://", 8);
    if (a->secure)
        url += 8;
    else if (!strncasecmp(url, "http://", 7))
        url += 7;
    a->host = url;
    slash = strchr(url, '/');
    a->path = root;
    if (slash) {
        // the host is cut off where the path began, so the path is kept a byte further on
        memmove(slash + 1, slash, strlen(slash) + 1);
        *slash = 0;
        a->path = slash + 1;
    }
    colon = strchr(url, ':');
    a->port = a->secure ? https : http;
    if (colon) {
        *colon = 0;
        a->port = colon + 1;
    }
    if (!*a->host) {
        fprintf(stderr, "wget: no host in the address\n");
        return -1;
    }
    return 0;
}

// Reads a line, passing over what there is no room for. Returns 0 at the end of the file, 1 if the
// line is whole and 2 if it is not.
static int read_line(FILE *in, char *line, int size)
{
    int c;

    if (!fgets(line, size, in))
        return 0;
    if (strchr(line, '\n'))
        return 1;
    while ((c = getc(in)) != EOF && c != '\n')
        ;
    return 2;
}

// Copies n bytes, or all there is if n is negative; returns how many, or -1.
static long long copy(FILE *from, int to, long long n, int show)
{
    static char buf[4096];
    long long done = 0;
    int shown = -1;

    while (n < 0 || done < n) {
        size_t want = n < 0 || n - done > (long long)sizeof buf ? sizeof buf : (size_t)(n - done);
        size_t got = fread(buf, 1, want, from);

        if (!got)
            break;
        if (write_all(to, buf, got) < 0) {
            perror("wget: write");
            return -1;
        }
        done += (long long)got;
        if (show && (int)(done * 100 / n) != shown) {
            shown = (int)(done * 100 / n);
            fprintf(stderr, "\r%d%%", shown);
        }
    }
    if (show)
        fprintf(stderr, "\r\033[K");
    return done;
}

// Starts tls joined to two pipes, and puts the request in the one it reads. Returns what it
// writes the answer to, or -1 after saying why.
static int ask_securely(const struct address *a, const char *request, size_t size, pid_t *tls)
{
    char *argv[] = { "tls", a->host, a->port, NULL, NULL };
    posix_spawn_file_actions_t actions;
    int in[2], out[2], err;

    if (unchecked) {
        argv[1] = "-k";
        argv[2] = a->host;
        argv[3] = a->port;
    }
    if (pipe(in) < 0) {
        perror("wget");
        return -1;
    }
    if (pipe(out) < 0) {
        perror("wget");
        close(in[0]);
        close(in[1]);
        return -1;
    }
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in[0], 0);
    posix_spawn_file_actions_adddup2(&actions, out[1], 1);
    for (int i = 0; i < 2; i++) {
        posix_spawn_file_actions_addclose(&actions, in[i]);
        posix_spawn_file_actions_addclose(&actions, out[i]);
    }
    err = posix_spawnp(tls, "tls", &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(in[0]);
    if (!err) {
        // a tls that cannot connect ends without reading this, and has said why
        signal(SIGPIPE, SIG_IGN);
        write_all(in[1], request, size);
        signal(SIGPIPE, SIG_DFL);
    }
    close(in[1]);
    close(out[1]);
    if (err) {
        fprintf(stderr, "wget: tls: %s\n", strerror(err));
        close(out[0]);
        return -1;
    }
    return out[0];
}

// Makes a whole address in `next` of the one a server sent on to, which may leave out what is
// the same as in the address it was asked for. Returns 0, or -1 after saying why.
static int complete(const struct address *a, char *next, size_t next_size)
{
    const char *scheme = a->secure ? "https" : "http";
    char server[300];
    int n, dir = (int)strcspn(a->path, "?");

    if (strstr(next, "://"))
        return 0;
    // the directory ends at the last slash before any question mark
    while (dir > 1 && a->path[dir - 1] != '/')
        dir--;
    // One that begins with two slashes lacks only the scheme, one with a single slash is a path
    // on the same server, and any other is a path from the directory of the one fetched.
    if (next[0] == '/' && next[1] == '/')
        n = snprintf(server, sizeof server, "%s:", scheme);
    else if (next[0] == '/')
        n = snprintf(server, sizeof server, "%s://%s:%s", scheme, a->host, a->port);
    else
        n = snprintf(server, sizeof server, "%s://%s:%s%.*s", scheme, a->host, a->port, dir, a->path);
    if (n < 0 || (size_t)n >= sizeof server || (size_t)n + strlen(next) >= next_size) {
        fprintf(stderr, "wget: the address the server sends on to is too long\n");
        return -1;
    }
    memmove(next + n, next, strlen(next) + 1);
    memcpy(next, server, (size_t)n);
    return 0;
}

// Reads a server's answer and writes the file. Returns 0 when it has been written, 1 on failure,
// 2 with `next` filled in when the server names another address to fetch instead, or -1 when
// there was no answer. `unmarked` is set if only the connection's end says where the file ends.
static int receive(FILE *in, const struct address *a, const char *output, char *next, size_t next_size, int *unmarked)
{
    static char line[ADDRESS + 100];
    int whole, status = 0, chunked = 0, cut_off = 0, out;
    long long length = -1, done = 0;

    if (!read_line(in, line, sizeof line) || sscanf(line, "HTTP/%*s %d", &status) != 1)
        return -1;
    next[0] = 0;
    while ((whole = read_line(in, line, sizeof line)) && line[0] != '\r' && line[0] != '\n') {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncasecmp(line, "Content-Length:", 15))
            length = atoll(line + 15);
        else if (!strncasecmp(line, "Transfer-Encoding:", 18) && strstr(line + 18, "chunked"))
            chunked = 1;
        else if (!strncasecmp(line, "Location:", 9)) {
            const char *to = line + 9 + strspn(line + 9, " \t");

            if (whole == 2 || strlen(to) >= next_size) {
                fprintf(stderr, "wget: the address the server sends on to is too long\n");
                return 1;
            }
            strcpy(next, to);
        }
    }
    if (status >= 300 && status < 400 && next[0])
        return complete(a, next, next_size) < 0 ? 1 : 2;
    if (status != 200) {
        fprintf(stderr, "wget: %s: the server answered %d\n", a->path, status);
        return 1;
    }

    if (!output) {
        const char *name = strrchr(a->path, '/') + 1;

        output = *name && !strchr(name, '?') ? name : "index.html";
    }
    out = strcmp(output, "-") ? open(output, O_WRONLY | O_CREAT | O_TRUNC, 0644) : 1;
    if (out < 0) {
        fprintf(stderr, "wget: %s: %s\n", output, strerror(errno));
        return 1;
    }
    if (chunked) {
        // each piece is its length in hexadecimal on a line, the bytes, and an empty line
        for (;;) {
            long long piece, got;

            cut_off = !fgets(line, sizeof line, in);
            piece = cut_off ? 0 : strtoll(line, NULL, 16);
            if (piece <= 0)
                break;
            got = copy(in, out, piece, 0);
            if (got < 0)
                return 1;
            done += got;
            cut_off = got < piece || !fgets(line, sizeof line, in);
            if (cut_off)
                break;
        }
    } else {
        done = copy(in, out, length, !quiet && out != 1 && length >= LARGE && isatty(2));
        if (done < 0)
            return 1;
        *unmarked = length < 0;
    }
    if (out != 1 && close(out) < 0) {
        fprintf(stderr, "wget: %s: %s\n", output, strerror(errno));
        return 1;
    }
    if (cut_off) {
        fprintf(stderr, "wget: the connection closed after %lld bytes, before the end of the file\n", done);
        return 1;
    }
    if (length >= 0 && !chunked && done < length) {
        fprintf(stderr, "wget: the connection closed after %lld of %lld bytes\n", done, length);
        return 1;
    }
    if (!quiet && out != 1)
        fprintf(stderr, "%s: %lld bytes\n", output, done);
    return 0;
}

// Fetches one address; returns as receive() does, except that it has said why if there was no
// answer and returns 1.
static int fetch(char *url, const char *output, char *next, size_t next_size)
{
    // room for the longest address that is taken, and the rest
    static char request[ADDRESS + 200];
    struct address a;
    int fd, size, result, unmarked = 0, status = 0;
    pid_t tls = 0;
    FILE *in;

    if (split(url, &a) < 0)
        return 1;
    // the older version of the protocol, in which the server closes the connection at the
    // end of the file
    size = snprintf(request, sizeof request, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: wget (Pimix)\r\nConnection: close\r\n\r\n",
                    a.path, a.host);
    if (size < 0 || (size_t)size >= sizeof request) {
        fprintf(stderr, "wget: the address is too long\n");
        return 1;
    }
    if (a.secure) {
        fd = ask_securely(&a, request, (size_t)size, &tls);
    } else {
        fd = net_connect("wget", a.host, a.port);
        if (fd >= 0)
            write_all(fd, request, (size_t)size);
    }
    if (fd < 0)
        return 1;
    in = fdopen(fd, "r");
    result = in ? receive(in, &a, output, next, next_size, &unmarked) : -1;
    if (in)
        fclose(in);
    else
        close(fd);
    if (tls) {
        while (waitpid(tls, &status, 0) < 0 && errno == EINTR)
            ;
        status = WIFEXITED(status) ? WEXITSTATUS(status) : 0;
    }
    if (result < 0) {
        // tls has said what went wrong with the connection
        if (status != 1)
            fprintf(stderr, "wget: %s did not answer as a web server does\n", a.host);
        return 1;
    }
    if (result == 0 && unmarked && status == 1)
        return 1;
    if (result == 0 && unmarked && status == UNMARKED_END)
        fprintf(stderr, "wget: %s did not mark the end of the file, so some of it may be missing\n", a.host);
    return result;
}

int main(int argc, char **argv)
{
    static const struct option names[] = { { "no-check-certificate", no_argument, &unchecked, 1 }, { 0 } };
    static char url[ADDRESS + 100], next[ADDRESS + 100];
    const char *output = NULL;
    int opt, result = 2;

    while ((opt = getopt_long(argc, argv, "qO:", names, NULL)) != -1) {
        switch (opt) {
        case 0:
            break;
        case 'q':
            quiet = 1;
            break;
        case 'O':
            output = optarg;
            break;
        default:
            return usage();
        }
    }
    if (argc - optind != 1 || strlen(argv[optind]) > ADDRESS)
        return usage();
    strcpy(url, argv[optind]);
    for (int i = 0; i <= REDIRECTS && result == 2; i++) {
        result = fetch(url, output, next, sizeof next - 2);
        strcpy(url, next);
    }
    if (result == 2)
        fprintf(stderr, "wget: sent from one address to another more than %d times\n", REDIRECTS);
    return result ? 1 : 0;
}
