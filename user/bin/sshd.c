// sshd: waits for ssh connections, and starts Dropbear's server for each.

#include <fcntl.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <syslog.h>

#include "netutil.h"

#define SESSIONS 4
// with little memory, so that connections on which nobody has logged in cannot fill it
#define SESSIONS_LITTLE 2
#define KEY      "/etc/ssh_host_key"
#define SERVER   "/bin/dropbear"

// What the server and the maker of keys are given for heap and stack on a board with little
// memory. It is less than ssh has, and enough because the server then leaves out the ways to agree
// on keys that need more, and because so little can be on its way to it at a time. A user's RSA key
// of 4096 bits needs the most.
#define LITTLE   (56 * 1024)
#define WINDOW_LITTLE "8192"
// how much a client may send before it waits, so that it goes on sending while the card is written to
#define WINDOW   "49152"

static pid_t sessions[SESSIONS];
static int little;
extern char **environ;

static void ended(int sig)
{
    (void)sig;
}

// Takes the sessions that have ended off the list, and returns a free place on it or NULL.
static pid_t *place(void)
{
    pid_t *free_one = NULL, pid;

    while ((pid = waitpid(-1, NULL, WNOHANG)) > 0) {
        for (int i = 0; i < SESSIONS; i++) {
            if (sessions[i] == pid)
                sessions[i] = 0;
        }
    }
    for (int i = 0; i < (little ? SESSIONS_LITTLE : SESSIONS); i++) {
        if (!sessions[i])
            free_one = &sessions[i];
    }
    return free_one;
}

static int start(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions, char **argv)
{
    posix_spawnattr_t attr;
    int err;

    posix_spawnattr_init(&attr);
    if (little) {
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETMEMORY_NP);
        posix_spawnattr_setmemory_np(&attr, LITTLE);
    }
    err = posix_spawn(pid, path, actions, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    return err;
}

// What this machine is known by to those who connect. It is made the first time and kept, as a
// client that finds another one warns that the machine may be an impostor.
static int have_key(void)
{
    char *argv[] = { "dropbearkey", "-t", "ed25519", "-f", KEY, NULL };
    pid_t pid;
    int err, status;

    if (access(KEY, F_OK) == 0)
        return 0;
    err = start(&pid, "/bin/dropbearkey", NULL, argv);
    if (err) {
        fprintf(stderr, "sshd: dropbearkey: %s\n", strerror(err));
        return -1;
    }
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    if (status) {
        fprintf(stderr, "sshd: %s could not be made\n", KEY);
        return -1;
    }
    return 0;
}

static int little_memory(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    unsigned long kb = 0;

    if (f) {
        fscanf(f, "MemTotal: %lu", &kb);
        fclose(f);
    }
    return kb < 1024;
}

static void begin(int sock, char **argv, int verbose)
{
    pid_t *session = place();
    const char *refusal = NULL;
    int on = 1;

    // so that an answer does not wait until the client has acknowledged what was sent before it
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    if (!session) {
        refusal = "sshd: too many are connected\r\n";
    } else {
        posix_spawn_file_actions_t actions;

        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, sock, 0);
        posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
        if (!verbose)
            posix_spawn_file_actions_adddup2(&actions, 1, 2);
        if (start(session, SERVER, &actions, argv)) {
            *session = 0;
            refusal = "sshd: there is not enough memory\r\n";
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    if (refusal) {
        // without the name in front, which the log has already
        syslog(LOG_WARNING, "%s refused: %.*s", net_peer(sock), (int)strcspn(refusal + 6, "\r"), refusal + 6);
        write(sock, refusal, strlen(refusal));
    }
    close(sock);
}

int main(int argc, char **argv)
{
    // -K has it notice within minutes that a client is gone without a word
    char *server[11] = { "dropbear", "-i", "-r", KEY, "-K", "60" };
    int n = 6, keys_only = 0, not_root = 0, verbose = 0, opt, listener;

    while ((opt = getopt(argc, argv, "svw")) != -1) {
        if (opt == 's')
            keys_only = 1;
        else if (opt == 'w')
            not_root = 1;
        else if (opt == 'v')
            verbose = 1;
        else
            goto usage;
    }
    if (argc - optind > 1) {
    usage:
        fprintf(stderr, "usage: sshd [-svw] [PORT]      -s lets in by key only, -w does not let root in,\n"
                        "                               -v says who connects\n");
        return 2;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "sshd: only root can let users in\n");
        return 1;
    }
    little = little_memory();
    server[n++] = "-W";
    server[n++] = little ? WINDOW_LITTLE : WINDOW;
    if (keys_only)
        server[n++] = "-s";
    if (not_root)
        server[n++] = "-w";
    listener = net_listen("sshd", optind < argc ? argv[optind] : "22");
    if (listener < 0 || have_key() < 0)
        return 1;
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    openlog("sshd", 0, LOG_DAEMON);
    syslog(LOG_INFO, "waiting on port %s", optind < argc ? argv[optind] : "22");
    signal(SIGPIPE, SIG_IGN);
    // without SA_RESTART, so that accept() ends and what is left of the session is collected
    sigaction(SIGCHLD, &(struct sigaction){ .sa_handler = ended }, NULL);

    for (;;) {
        int sock = accept4(listener, NULL, NULL, SOCK_CLOEXEC);

        if (sock >= 0) {
            begin(sock, server, verbose);
        } else if (errno == EINTR) {
            place();
        } else {
            perror("sshd: accept");
            sleep(1);
        }
    }
}
