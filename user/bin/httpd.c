// httpd: a web server for the files in a directory.
//
// It answers one request at a time, reads files and never writes them, and gives a list for a
// directory that has no index.html.

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <syslog.h>

#include "netutil.h"

static const char *root = "/var/www";
// the status that the request being served was answered with, for the log, or 0
static int answered;

static const struct {
    const char *ending;
    const char *type;
} types[] = {
    { ".html", "text/html" }, { ".htm", "text/html" }, { ".txt", "text/plain" }, { ".css", "text/css" },
    { ".js", "text/javascript" }, { ".json", "application/json" }, { ".png", "image/png" },
    { ".jpg", "image/jpeg" }, { ".gif", "image/gif" }, { ".svg", "image/svg+xml" }, { ".wav", "audio/wav" },
    { ".c", "text/plain" }, { ".h", "text/plain" }, { ".sh", "text/plain" }, { ".md", "text/plain" },
};

static const char *type_of(const char *path)
{
    size_t n = strlen(path);

    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) {
        size_t e = strlen(types[i].ending);

        if (n >= e && !strcasecmp(path + n - e, types[i].ending))
            return types[i].type;
    }
    return "application/octet-stream";
}

static void answer(FILE *out, int status, const char *meaning, const char *type, long long length)
{
    answered = status;
    fprintf(out, "HTTP/1.0 %d %s\r\nServer: httpd (Pimix)\r\nConnection: close\r\nContent-Type: %s\r\n", status, meaning, type);
    if (length >= 0)
        fprintf(out, "Content-Length: %lld\r\n", length);
    fputs("\r\n", out);
}

static void refuse(FILE *out, int status, const char *meaning)
{
    answer(out, status, meaning, "text/plain", (long long)strlen(meaning) + 1);
    fprintf(out, "%s\n", meaning);
}

// Turns %41 and the like into the characters they stand for, in place, and cuts off whatever
// follows a question mark; -1 if the path would leave the directory being served, or has a
// character in it that would cut it short.
static int clean(char *path)
{
    char *to = path;

    for (char *from = path; *from && *from != '?'; from++) {
        if (*from == '%' && from[1] && from[2]) {
            char hex[3] = { from[1], from[2], 0 };

            *to = (char)strtol(hex, NULL, 16);
            if (!*to++)
                return -1;
            from += 2;
        } else {
            *to++ = *from;
        }
    }
    *to = 0;
    if (path[0] != '/' || strstr(path, "/../") || (to - path >= 3 && !strcmp(to - 3, "/..")))
        return -1;
    return 0;
}

// Text in a page, with the characters that HTML gives a meaning to written as entities, so that
// a file's name cannot add to the page.
static void put_html(FILE *out, const char *s)
{
    for (; *s; s++) {
        if (*s == '&')
            fputs("&amp;", out);
        else if (*s == '<')
            fputs("&lt;", out);
        else if (*s == '>')
            fputs("&gt;", out);
        else if (*s == '"')
            fputs("&quot;", out);
        else if (*s == '\'')
            fputs("&#39;", out);
        else
            putc(*s, out);
    }
}

// A file's name in a link, with all but the characters a URL may carry as they are written as
// %XX, so that a name with a space, a # or a ? in it still leads to the file.
static void put_url(FILE *out, const char *s)
{
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;

        if (isalnum(c) || strchr("-._~", c))
            putc(c, out);
        else
            fprintf(out, "%%%02X", c);
    }
}

static void list(FILE *out, const char *path, const char *shown, int head)
{
    DIR *dir = opendir(path);
    struct dirent *entry;

    if (!dir) {
        refuse(out, 403, "Forbidden");
        return;
    }
    answer(out, 200, "OK", "text/html", -1);
    if (!head) {
        const char *slash;

        fputs("<html><head><title>", out);
        put_html(out, shown);
        fputs("</title></head><body><h1>", out);
        put_html(out, shown);
        fputs("</h1><ul>\n", out);
        while ((entry = readdir(dir)) != NULL) {
            if (!strcmp(entry->d_name, "."))
                continue;
            slash = entry->d_type == DT_DIR ? "/" : "";
            fputs("<li><a href=\"", out);
            put_url(out, entry->d_name);
            fprintf(out, "%s\">", slash);
            put_html(out, entry->d_name);
            fprintf(out, "%s</a></li>\n", slash);
        }
        fputs("</ul></body></html>\n", out);
    }
    closedir(dir);
}

static void serve(int sock)
{
    static char line[1024], path[1200], buf[4096];
    FILE *in = fdopen(dup(sock), "r"), *out = fdopen(sock, "w");
    char method[8], wanted[900];
    struct stat st;
    int head, fd;
    ssize_t n;

    answered = 0;
    if (!in || !out || !fgets(line, sizeof line, in) || sscanf(line, "%7s %899s", method, wanted) != 2)
        goto done;
    // the rest of what was asked is read and not used
    while (fgets(line, sizeof line, in) && line[0] != '\r' && line[0] != '\n')
        ;
    head = !strcmp(method, "HEAD");
    if (!head && strcmp(method, "GET")) {
        refuse(out, 405, "Method Not Allowed");
        goto done;
    }
    if (clean(wanted) < 0) {
        refuse(out, 400, "Bad Request");
        goto done;
    }
    snprintf(path, sizeof path, "%s%s", root, wanted);
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        size_t n_path = strlen(path);

        // without the slash, the links in a directory's page would lead to its parent's files
        if (wanted[strlen(wanted) - 1] != '/') {
            answered = 301;
            fprintf(out, "HTTP/1.0 301 Moved Permanently\r\nLocation: %s/\r\nContent-Length: 0\r\n\r\n", wanted);
            goto done;
        }
        snprintf(path + n_path, sizeof path - n_path, "index.html");
        if (stat(path, &st) < 0) {
            path[n_path] = 0;
            list(out, path, wanted, head);
            goto done;
        }
    }
    fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        refuse(out, fd < 0 && errno == EACCES ? 403 : 404, fd < 0 && errno == EACCES ? "Forbidden" : "Not Found");
        if (fd >= 0)
            close(fd);
        goto done;
    }
    answer(out, 200, "OK", type_of(path), (long long)st.st_size);
    fflush(out);
    while (!head && (n = read(fd, buf, sizeof buf)) > 0) {
        if (write_all(sock, buf, (size_t)n) < 0)
            break;
    }
    close(fd);
done:
    if (answered)
        syslog(LOG_INFO, "%s %d %s %s", net_peer(sock), answered, method, wanted);
    if (in)
        fclose(in);
    if (out)
        fclose(out);
    else
        close(sock);
}

int main(int argc, char **argv)
{
    const char *port = "80";
    int opt, listener;

    while ((opt = getopt(argc, argv, "p:")) != -1) {
        if (opt != 'p') {
            fprintf(stderr, "usage: httpd [-p PORT] [DIRECTORY]      port 80 and /var/www if not given\n");
            return 2;
        }
        port = optarg;
    }
    if (optind < argc)
        root = argv[optind];
    listener = net_listen("httpd", port);
    if (listener < 0)
        return 1;
    // Root was needed only to listen on a port below 1024. What is read from the network
    // from here on is read by a user who can do nothing but read what everyone may.
    if (geteuid() == 0) {
        const struct passwd *nobody = getpwnam("nobody");

        if (!nobody || setgroups(0, NULL) < 0 || setgid(nobody->pw_gid) < 0 || setuid(nobody->pw_uid) < 0) {
            fprintf(stderr, "httpd: cannot become the user nobody, and will not serve as root\n");
            return 1;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    openlog("httpd", 0, LOG_DAEMON);
    syslog(LOG_INFO, "serving %s on port %s", root, port);
    for (;;) {
        // a browser that connects and then says nothing is not waited for for ever
        struct timeval patience = { .tv_sec = 10 };
        int sock = accept(listener, NULL, NULL);

        if (sock < 0)
            continue;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof patience);
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof patience);
        serve(sock);
    }
}
