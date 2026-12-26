// ftpd: lets the users of this machine read and write their files from another with an FTP
// client. Each connection is served by a copy of this program started for it, which becomes
// the user once the password has been given, so that it can do only what the user could.
//
// Passwords and files cross the network as they are, so it is for a network on which nobody
// is listening who should not.

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

#include "account.h"
#include "netutil.h"

// How long a client is waited for: to send its next command, and to connect for a transfer.
#define IDLE_MS    300000
#define CONNECT_MS 20000

extern char **environ;

static FILE *control;
// where the client is to connect for the next transfer, or -1
static int passive = -1;
static char renaming[1024];
// the name given by USER, and whether its password has been given since
static char user[64];
static int logged_in;

static void reply(const char *format, ...)
{
    va_list ap;

    va_start(ap, format);
    vfprintf(control, format, ap);
    va_end(ap);
    fputs("\r\n", control);
    fflush(control);
}

static void failed(const char *what)
{
    reply("550 %s: %s", what, strerror(errno));
}

// Waits for connections on a port of this machine's choosing and tells the client which.
static void enter_passive(int extended)
{
    struct sockaddr_in here;
    socklen_t size = sizeof here;
    const uint8_t *a = (const uint8_t *)&here.sin_addr;
    int port;

    if (passive >= 0)
        close(passive);
    // the address is the one the client reached this machine at
    getsockname(fileno(control), (struct sockaddr *)&here, &size);
    here.sin_port = 0;
    passive = socket(AF_INET, SOCK_STREAM, 0);
    if (passive < 0 || bind(passive, (struct sockaddr *)&here, sizeof here) < 0 || listen(passive, 1) < 0 ||
        getsockname(passive, (struct sockaddr *)&here, &size) < 0) {
        reply("425 No port for the transfer: %s", strerror(errno));
        if (passive >= 0)
            close(passive);
        passive = -1;
        return;
    }
    port = ntohs(here.sin_port);
    if (extended)
        reply("229 Entering Extended Passive Mode (|||%d|)", port);
    else
        reply("227 Entering Passive Mode (%u,%u,%u,%u,%d,%d)", a[0], a[1], a[2], a[3], port >> 8, port & 255);
}

// The connection the client makes for a transfer, or -1 after telling the client why not.
static int data_connection(void)
{
    struct pollfd p = { .fd = passive, .events = POLLIN };
    int data = -1;

    if (passive < 0) {
        reply("425 Use PASV first");
        return -1;
    }
    if (poll(&p, 1, CONNECT_MS) > 0)
        data = accept(passive, NULL, NULL);
    close(passive);
    passive = -1;
    if (data < 0)
        reply("425 No connection was made for the transfer");
    else
        reply("150 Here it comes");
    return data;
}

static void list(const char *path, int names_only)
{
    DIR *dir = opendir(*path ? path : ".");
    struct dirent *entry;
    int data;
    FILE *out;

    if (!dir) {
        failed(path);
        return;
    }
    data = data_connection();
    out = data < 0 ? NULL : fdopen(data, "w");
    while (out && (entry = readdir(dir)) != NULL) {
        char full[1280], when[20], mode[] = "----------";
        struct stat st;

        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        if (names_only) {
            fprintf(out, "%s\r\n", entry->d_name);
            continue;
        }
        snprintf(full, sizeof full, "%s/%s", *path ? path : ".", entry->d_name);
        if (lstat(full, &st) < 0)
            continue;
        mode[0] = S_ISDIR(st.st_mode) ? 'd' : S_ISLNK(st.st_mode) ? 'l' : '-';
        for (int bit = 0; bit < 9; bit++) {
            if (st.st_mode & (0400 >> bit))
                mode[1 + bit] = "rwx"[bit % 3];
        }
        strftime(when, sizeof when, "%b %d %H:%M", gmtime(&st.st_mtime));
        fprintf(out, "%s %3u %-8u %-8u %10lld %s %s\r\n", mode, (unsigned)st.st_nlink, (unsigned)st.st_uid,
                (unsigned)st.st_gid, (long long)st.st_size, when, entry->d_name);
    }
    closedir(dir);
    if (out) {
        fclose(out);
        reply("226 That is all");
    }
}

// Copies from one descriptor to another until the first ends; 0, or -1 with errno set.
static int copy(int from, int to)
{
    static char buf[4096];
    ssize_t n;

    while ((n = read(from, buf, sizeof buf)) != 0) {
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || write_all(to, buf, (size_t)n) < 0)
            return -1;
    }
    return 0;
}

static void transfer(const char *path, int storing, int appending)
{
    int file = storing ? open(path, O_WRONLY | O_CREAT | (appending ? O_APPEND : O_TRUNC), 0644) : open(path, O_RDONLY);
    struct stat st;
    int data, err;

    if (file < 0 || (!storing && (fstat(file, &st) < 0 || !S_ISREG(st.st_mode)))) {
        if (file >= 0) {
            close(file);
            errno = EISDIR;
        }
        failed(path);
        return;
    }
    data = data_connection();
    if (data < 0) {
        close(file);
        return;
    }
    err = storing ? copy(data, file) : copy(file, data);
    // the client is told that it is done, so it has to be on the card
    if (!err && storing)
        err = fsync(file);
    if (close(file) < 0)
        err = -1;
    close(data);
    if (err)
        reply("451 The transfer stopped: %s", strerror(errno));
    else
        reply("226 Done");
}

// Checks the password for the name given before it, and becomes that user.
static void log_in(const char *password)
{
    char hash[HASH_MAX];
    const struct passwd *pw = user[0] ? getpwnam(user) : NULL;

    // an account without a password is open only at a terminal of this machine
    if (!pw || account_hash(user, hash, sizeof hash) < 0 || !account_check(hash, password)) {
        // a name that is no user's may be a password typed too soon, and is not put in the log
        if (pw)
            syslog(LOG_WARNING, "%s refused from %s", user, net_peer(0));
        else
            syslog(LOG_WARNING, "refused from %s: no such user", net_peer(0));
        sleep(2);
        reply("530 That name and password do not go together");
        return;
    }
    syslog(LOG_INFO, "%s logged in from %s", user, net_peer(0));
    if (account_become(pw) < 0) {
        reply("530 Could not become %s: %s", user, strerror(errno));
        return;
    }
    if (chdir(pw->pw_dir) < 0 && chdir("/") < 0) {
        reply("530 No directory to start in");
        return;
    }
    logged_in = 1;
    reply("230 Welcome, %s", user);
}

// Serves the one client whose connection is the standard input.
static int session(void)
{
    char line[1100], cwd[1024];

    control = fdopen(0, "r+");
    if (!control)
        return 1;
    signal(SIGPIPE, SIG_IGN);
    openlog("ftpd", 0, LOG_AUTH);
    reply("220 Pimix ftpd");
    for (;;) {
        struct pollfd p = { .fd = 0, .events = POLLIN };
        char *arg;

        if (poll(&p, 1, IDLE_MS) <= 0 || !fgets(line, sizeof line, control))
            return 0;
        line[strcspn(line, "\r\n")] = 0;
        arg = strchr(line, ' ');
        if (arg)
            *arg++ = 0;
        else
            arg = line + strlen(line);

        if (!strcasecmp(line, "USER")) {
            if (logged_in) {
                reply("530 Connect again to be someone else");
            } else {
                snprintf(user, sizeof user, "%s", arg);
                reply("331 And the password?");
            }
        } else if (!strcasecmp(line, "PASS")) {
            if (logged_in)
                reply("230 Already in");
            else
                log_in(arg);
        } else if (!strcasecmp(line, "QUIT")) {
            reply("221 Goodbye");
            return 0;
        } else if (!logged_in) {
            reply("530 Give a name and a password first");
        } else if (!strcasecmp(line, "SYST")) {
            reply("215 UNIX Type: L8");
        } else if (!strcasecmp(line, "FEAT")) {
            reply("211-Extensions:\r\n SIZE\r\n EPSV\r\n211 End");
        } else if (!strcasecmp(line, "TYPE") || !strcasecmp(line, "MODE") || !strcasecmp(line, "STRU")) {
            // every file is sent as the bytes it is, whatever is asked for
            reply("200 As you wish");
        } else if (!strcasecmp(line, "NOOP")) {
            reply("200 Still here");
        } else if (!strcasecmp(line, "PWD") || !strcasecmp(line, "XPWD")) {
            reply("257 \"%s\"", getcwd(cwd, sizeof cwd) ? cwd : "/");
        } else if (!strcasecmp(line, "CWD") || !strcasecmp(line, "CDUP")) {
            if (chdir(line[1] == 'D' || line[1] == 'd' ? ".." : arg) < 0)
                failed(arg);
            else
                reply("250 Changed");
        } else if (!strcasecmp(line, "PASV") || !strcasecmp(line, "EPSV")) {
            enter_passive(line[0] == 'E' || line[0] == 'e');
        } else if (!strcasecmp(line, "LIST") || !strcasecmp(line, "NLST")) {
            // clients send ls's options here, which mean nothing to this
            while (*arg == '-')
                arg += strcspn(arg, " ") + strspn(arg + strcspn(arg, " "), " ");
            list(arg, line[0] == 'N' || line[0] == 'n');
        } else if (!strcasecmp(line, "RETR")) {
            transfer(arg, 0, 0);
        } else if (!strcasecmp(line, "STOR") || !strcasecmp(line, "APPE")) {
            transfer(arg, 1, line[0] == 'A' || line[0] == 'a');
        } else if (!strcasecmp(line, "SIZE")) {
            struct stat st;

            if (stat(arg, &st) < 0 || !S_ISREG(st.st_mode))
                reply("550 %s: not a file that can be read", arg);
            else
                reply("213 %lld", (long long)st.st_size);
        } else if (!strcasecmp(line, "DELE")) {
            if (unlink(arg) < 0)
                failed(arg);
            else
                reply("250 Deleted");
        } else if (!strcasecmp(line, "MKD") || !strcasecmp(line, "XMKD")) {
            if (mkdir(arg, 0755) < 0)
                failed(arg);
            else
                reply("257 \"%s\" made", arg);
        } else if (!strcasecmp(line, "RMD") || !strcasecmp(line, "XRMD")) {
            if (rmdir(arg) < 0)
                failed(arg);
            else
                reply("250 Removed");
        } else if (!strcasecmp(line, "RNFR")) {
            snprintf(renaming, sizeof renaming, "%s", arg);
            reply("350 And its new name?");
        } else if (!strcasecmp(line, "RNTO")) {
            if (!renaming[0])
                reply("503 RNFR comes first");
            else if (rename(renaming, arg) < 0)
                failed(arg);
            else
                reply("250 Renamed");
            renaming[0] = 0;
        } else {
            reply("502 %s is not something this server does", line);
        }
    }
}

int main(int argc, char **argv)
{
    const char *port = "21";
    int listener;

    // how this program starts the copy of itself that serves a connection
    if (argc == 2 && !strcmp(argv[1], "-s"))
        return session();
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        fprintf(stderr, "usage: ftpd [PORT]\n");
        return 2;
    }
    if (argc == 2)
        port = argv[1];
    listener = net_listen("ftpd", port);
    if (listener < 0)
        return 1;
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    openlog("ftpd", 0, LOG_DAEMON);
    syslog(LOG_INFO, "waiting on port %s", port);
    for (;;) {
        struct pollfd p = { .fd = listener, .events = POLLIN };
        // the wait ends every second so that copies that have finished are collected
        int sock = poll(&p, 1, 1000) > 0 ? accept4(listener, NULL, NULL, SOCK_CLOEXEC) : -1;
        posix_spawn_file_actions_t actions;
        char *arguments[] = { "ftpd", "-s", NULL };
        pid_t pid;

        while (waitpid(-1, NULL, WNOHANG) > 0)
            ;
        if (sock < 0)
            continue;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, sock, 0);
        posix_spawn_file_actions_adddup2(&actions, sock, 1);
        if (posix_spawn(&pid, "/bin/ftpd", &actions, NULL, arguments, environ)) {
            static const char busy[] = "421 No room for another connection\r\n";

            write(sock, busy, sizeof busy - 1);
            syslog(LOG_ERR, "no room for a connection from %s", net_peer(sock));
        }
        posix_spawn_file_actions_destroy(&actions);
        close(sock);
    }
}
