// ftp: fetches files from an FTP server and sends files to it.
//
// Commands are read from the standard input, so a script can give them as well as a person.

#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <termios.h>

#include "netutil.h"

static FILE *control;
static const char *server;
static int interactive;

// Reads the server's answer to the end, showing it if asked; returns its number, or -1 if the
// connection has gone.
static int answer(char *text, size_t size, int show)
{
    char line[512];
    int code = -1;

    // an answer of several lines ends with one that has a space after the number
    while (fgets(line, sizeof line, control)) {
        if (show)
            fputs(line, stdout);
        if (strlen(line) >= 4 && line[3] == ' ' && line[0] >= '1' && line[0] <= '5') {
            code = atoi(line);
            if (text)
                snprintf(text, size, "%.*s", (int)size - 1, line + 4);
            break;
        }
    }
    if (code < 0)
        fprintf(stderr, "ftp: %s closed the connection\n", server);
    return code;
}

static int command(int show, const char *format, ...)
{
    va_list ap;

    va_start(ap, format);
    vfprintf(control, format, ap);
    va_end(ap);
    fputs("\r\n", control);
    fflush(control);
    return answer(NULL, 0, show);
}

// Asks the server where to connect for a transfer and connects there; -1 on failure.
static int data_connection(void)
{
    char text[256], port[8];
    unsigned h[4], p[2];
    const char *numbers;

    fputs("PASV\r\n", control);
    fflush(control);
    if (answer(text, sizeof text, 0) != 227 || !(numbers = strchr(text, '(')) ||
        sscanf(numbers, "(%u,%u,%u,%u,%u,%u)", &h[0], &h[1], &h[2], &h[3], &p[0], &p[1]) != 6) {
        fprintf(stderr, "ftp: the server gave no port for the transfer\n");
        return -1;
    }
    snprintf(port, sizeof port, "%u", p[0] << 8 | p[1]);
    // the address is the one the server was reached at: what it gives may be one that only
    // makes sense on its own network
    return net_connect("ftp", server, port);
}

static int copy(int from, int to, long long *total)
{
    static char buf[4096];
    ssize_t n;

    *total = 0;
    while ((n = read(from, buf, sizeof buf)) != 0) {
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || write_all(to, buf, (size_t)n) < 0)
            return -1;
        *total += n;
    }
    return 0;
}

// A transfer in either direction: `file` is -1 to show what arrives.
static int transfer(const char *verb, const char *remote, int file, int sending)
{
    int data = data_connection(), code, err;
    long long total;

    if (data < 0)
        return 1;
    code = *remote ? command(0, "%s %s", verb, remote) : command(0, "%s", verb);
    if (code < 100 || code >= 200) {
        fprintf(stderr, "ftp: %s %s: the server refused (%d)\n", verb, remote, code);
        close(data);
        return 1;
    }
    err = sending ? copy(file, data, &total) : copy(data, file < 0 ? 1 : file, &total);
    if (err)
        perror("ftp");
    close(data);
    code = answer(NULL, 0, 0);
    if (!err && file >= 0 && interactive)
        printf("%lld bytes\n", total);
    return err || code < 200 || code >= 300;
}

static const char *base(const char *path)
{
    const char *slash = strrchr(path, '/');

    return slash ? slash + 1 : path;
}

static int get(const char *remote, const char *local)
{
    int file = open(local, O_WRONLY | O_CREAT | O_TRUNC, 0644), failed;

    if (file < 0) {
        fprintf(stderr, "ftp: %s: %s\n", local, strerror(errno));
        return 1;
    }
    failed = transfer("RETR", remote, file, 0);
    if (close(file) < 0)
        failed = 1;
    return failed;
}

static int put(const char *local, const char *remote)
{
    int file = open(local, O_RDONLY), failed;

    if (file < 0) {
        fprintf(stderr, "ftp: %s: %s\n", local, strerror(errno));
        return 1;
    }
    failed = transfer("STOR", remote, file, 1);
    close(file);
    return failed;
}

static void help(void)
{
    puts("ls [DIRECTORY]         what is in a directory on the server\n"
         "cd DIRECTORY           changes the directory on the server\n"
         "pwd                    prints the directory on the server\n"
         "lcd DIRECTORY          changes the directory here\n"
         "get FILE [AS]          fetches a file\n"
         "put FILE [AS]          sends a file\n"
         "cat FILE               shows a file on the server\n"
         "rm FILE                removes a file on the server\n"
         "mkdir DIRECTORY        makes a directory on the server\n"
         "rmdir DIRECTORY        removes an empty directory on the server\n"
         "mv FROM TO             renames a file on the server\n"
         "quit                   ends the connection");
}

// Does one command; returns 0, 1 if it failed, or -1 to end.
static int obey(char *line)
{
    char *word[3] = { NULL, NULL, NULL };
    int n = 0, code;

    for (char *p = strtok(line, " \t\r\n"); p && n < 3; p = strtok(NULL, " \t\r\n"))
        word[n++] = p;
    if (!n)
        return 0;
    if (!strcmp(word[0], "quit") || !strcmp(word[0], "bye") || !strcmp(word[0], "exit"))
        return -1;
    if (!strcmp(word[0], "help") || !strcmp(word[0], "?")) {
        help();
        return 0;
    }
    if (!strcmp(word[0], "ls") || !strcmp(word[0], "dir"))
        return transfer("LIST", n > 1 ? word[1] : "", -1, 0);
    if (!strcmp(word[0], "pwd"))
        return command(1, "PWD") != 257;
    if (!strcmp(word[0], "bin") || !strcmp(word[0], "binary"))
        return command(0, "TYPE I") != 200;
    if (n < 2) {
        fprintf(stderr, "ftp: %s needs a name; \"help\" lists the commands\n", word[0]);
        return 1;
    }
    if (!strcmp(word[0], "lcd")) {
        if (chdir(word[1]) < 0) {
            fprintf(stderr, "ftp: %s: %s\n", word[1], strerror(errno));
            return 1;
        }
        return 0;
    }
    if (!strcmp(word[0], "get"))
        return get(word[1], n > 2 ? word[2] : base(word[1]));
    if (!strcmp(word[0], "put"))
        return put(word[1], n > 2 ? word[2] : base(word[1]));
    if (!strcmp(word[0], "cat"))
        return transfer("RETR", word[1], -1, 0);
    if (!strcmp(word[0], "cd"))
        code = command(0, "CWD %s", word[1]);
    else if (!strcmp(word[0], "rm") || !strcmp(word[0], "delete"))
        code = command(0, "DELE %s", word[1]);
    else if (!strcmp(word[0], "mkdir"))
        code = command(0, "MKD %s", word[1]);
    else if (!strcmp(word[0], "rmdir"))
        code = command(0, "RMD %s", word[1]);
    else if (!strcmp(word[0], "mv") && n < 3) {
        fprintf(stderr, "ftp: mv needs the name the file has and the one it is to have\n");
        return 1;
    } else if (!strcmp(word[0], "mv"))
        code = command(0, "RNFR %s", word[1]) == 350 ? command(0, "RNTO %s", word[2]) : 550;
    else {
        fprintf(stderr, "ftp: no such command as %s; \"help\" lists them\n", word[0]);
        return 1;
    }
    if (code < 200 || code >= 300) {
        fprintf(stderr, "ftp: %s %s: the server refused (%d)\n", word[0], word[1], code);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    // the name is the one logged in here unless another is given, as it most often is the same
    const char *user = getenv("USER"), *password = NULL;
    char line[1024], asked[128];
    int opt, sock, code, failures = 0;

    while ((opt = getopt(argc, argv, "u:")) != -1) {
        if (opt != 'u')
            goto usage;
        user = optarg;
    }
    if (!user || !strcmp(user, "anonymous")) {
        user = "anonymous";
        password = "pimix@";
    }
    if (argc - optind < 1 || argc - optind > 2) {
    usage:
        fprintf(stderr, "usage: ftp [-u USER] HOST [PORT]      then \"help\" lists the commands; the user is\n"
                        "                                      the one logged in here unless -u gives another,\n"
                        "                                      and the password is asked for\n");
        return 2;
    }
    server = argv[optind];
    interactive = isatty(0);
    sock = net_connect("ftp", server, argc - optind == 2 ? argv[optind + 1] : "21");
    control = sock < 0 ? NULL : fdopen(sock, "r+");
    if (!control || answer(NULL, 0, interactive) != 220)
        return 1;
    code = command(0, "USER %s", user);
    if (code == 331) {
        if (!password) {
            struct termios was, quiet;
            int shown = tcgetattr(0, &was) == 0;

            fputs("Password: ", stderr);
            if (shown) {
                quiet = was;
                quiet.c_lflag &= ~(tcflag_t)ECHO;
                tcsetattr(0, TCSAFLUSH, &quiet);
            }
            if (!fgets(asked, sizeof asked, stdin))
                asked[0] = 0;
            asked[strcspn(asked, "\n")] = 0;
            if (shown) {
                tcsetattr(0, TCSAFLUSH, &was);
                fputc('\n', stderr);
            }
            password = asked;
        }
        code = command(0, "PASS %s", password);
    }
    if (code != 230) {
        fprintf(stderr, "ftp: %s does not let %s in (%d)\n", server, user, code);
        return 1;
    }
    // files are to arrive as the bytes they are
    command(0, "TYPE I");
    for (;;) {
        int result;

        if (interactive) {
            fputs("ftp> ", stdout);
            fflush(stdout);
        }
        if (!fgets(line, sizeof line, stdin))
            break;
        result = obey(line);
        if (result < 0)
            break;
        failures += result;
    }
    command(0, "QUIT");
    return failures ? 1 : 0;
}
