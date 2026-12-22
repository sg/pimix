// wget: fetches a file from a web server.

#include <fcntl.h>
#include <stdlib.h>
#include <strings.h>

#include "netutil.h"

#define REDIRECTS 5

static int quiet;

static int usage(void)
{
    fprintf(stderr, "usage: wget [-q] [-O FILE] http://HOST[:PORT]/PATH      -O - writes to the standard output\n");
    return 2;
}

// Splits a URL in place; 0, or -1 after saying why it cannot be fetched.
static int split(char *url, char **host, char **port, char **path)
{
    static char root[] = "/", http[] = "80";
    char *slash, *colon;

    if (!strncasecmp(url, "https://", 8)) {
        fprintf(stderr, "wget: https is not supported: %s\n", url);
        return -1;
    }
    if (!strncasecmp(url, "http://", 7))
        url += 7;
    *host = url;
    slash = strchr(url, '/');
    *path = root;
    if (slash) {
        // the host is cut off where the path began, so the path is kept a byte further on
        memmove(slash + 1, slash, strlen(slash) + 1);
        *slash = 0;
        *path = slash + 1;
    }
    colon = strchr(url, ':');
    *port = http;
    if (colon) {
        *colon = 0;
        *port = colon + 1;
    }
    if (!**host) {
        fprintf(stderr, "wget: no host in the address\n");
        return -1;
    }
    return 0;
}

// Copies n bytes, or all there is if n is negative; returns how many, or -1.
static long long copy(FILE *from, int to, long long n)
{
    static char buf[4096];
    long long done = 0;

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
    }
    return done;
}

// Fetches one address. Returns 0 when the file has been written, 1 on failure, or 2 with
// `next` filled in when the server names another address to fetch instead.
static int fetch(char *url, const char *output, char *next, size_t next_size)
{
    char *host, *port, *path, line[512];
    int sock, status = 0, chunked = 0, out;
    long long length = -1, done = 0;
    FILE *in;

    if (split(url, &host, &port, &path) < 0)
        return 1;
    sock = net_connect("wget", host, port);
    if (sock < 0)
        return 1;
    // the older version of the protocol, in which the server closes the connection at the
    // end of the file
    dprintf(sock, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: wget (Pimix)\r\nConnection: close\r\n\r\n", path, host);
    in = fdopen(sock, "r");
    if (!in || !fgets(line, sizeof line, in) || sscanf(line, "HTTP/%*s %d", &status) != 1) {
        fprintf(stderr, "wget: %s did not answer as a web server does\n", host);
        return 1;
    }
    next[0] = 0;
    while (fgets(line, sizeof line, in) && line[0] != '\r' && line[0] != '\n') {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncasecmp(line, "Content-Length:", 15))
            length = atoll(line + 15);
        else if (!strncasecmp(line, "Transfer-Encoding:", 18) && strstr(line + 18, "chunked"))
            chunked = 1;
        else if (!strncasecmp(line, "Location:", 9))
            snprintf(next, next_size, "%s", line + 9 + strspn(line + 9, " \t"));
    }
    if (status >= 300 && status < 400 && next[0]) {
        // An address without "http://" is relative: one that begins with two slashes lacks only
        // the scheme, one with a single slash is a path on the same server, and any other is a
        // path from the directory of the one fetched.
        if (!strstr(next, "://")) {
            char server[300];
            int n, dir = (int)strcspn(path, "?");

            // the directory ends at the last slash before any question mark
            while (dir > 1 && path[dir - 1] != '/')
                dir--;
            if (next[0] == '/' && next[1] == '/')
                n = snprintf(server, sizeof server, "http:");
            else if (next[0] == '/')
                n = snprintf(server, sizeof server, "http://%s:%s", host, port);
            else
                n = snprintf(server, sizeof server, "http://%s:%s%.*s", host, port, dir, path);
            if (n < 0 || (size_t)n >= sizeof server || (size_t)n + strlen(next) >= next_size) {
                fprintf(stderr, "wget: the address the server sends on to is too long\n");
                fclose(in);
                return 1;
            }
            memmove(next + n, next, strlen(next) + 1);
            memcpy(next, server, (size_t)n);
        }
        fclose(in);
        return 2;
    }
    if (status != 200) {
        fprintf(stderr, "wget: %s: the server answered %d\n", path, status);
        fclose(in);
        return 1;
    }

    if (!output) {
        const char *name = strrchr(path, '/') + 1;

        output = *name && !strchr(name, '?') ? name : "index.html";
    }
    out = strcmp(output, "-") ? open(output, O_WRONLY | O_CREAT | O_TRUNC, 0644) : 1;
    if (out < 0) {
        fprintf(stderr, "wget: %s: %s\n", output, strerror(errno));
        fclose(in);
        return 1;
    }
    if (chunked) {
        // each piece is its length in hexadecimal on a line, the bytes, and an empty line
        while (fgets(line, sizeof line, in)) {
            long long piece = strtoll(line, NULL, 16), got;

            if (piece <= 0)
                break;
            got = copy(in, out, piece);
            if (got < 0)
                return 1;
            done += got;
            if (got < piece || !fgets(line, sizeof line, in))
                break;
        }
    } else {
        done = copy(in, out, length);
        if (done < 0)
            return 1;
    }
    fclose(in);
    if (out != 1 && close(out) < 0) {
        fprintf(stderr, "wget: %s: %s\n", output, strerror(errno));
        return 1;
    }
    if (length >= 0 && done < length) {
        fprintf(stderr, "wget: the connection closed after %lld of %lld bytes\n", done, length);
        return 1;
    }
    if (!quiet && out != 1)
        fprintf(stderr, "%s: %lld bytes\n", output, done);
    return 0;
}

int main(int argc, char **argv)
{
    static char url[600], next[600];
    const char *output = NULL;
    int opt, result = 2;

    while ((opt = getopt(argc, argv, "qO:")) != -1) {
        switch (opt) {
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
    if (argc - optind != 1 || strlen(argv[optind]) > 500)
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
