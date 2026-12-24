// login: asks who is there and for their password, and starts their shell on this terminal.

#include <errno.h>
#include <sys/stat.h>

#include "account.h"

#define TRIES 3

int main(int argc, char **argv)
{
    char name[64] = "", typed[128], hash[HASH_MAX], host[64] = "pimix";
    const char *term = getenv("TERM");
    int remote = 0, opt;

    while ((opt = getopt(argc, argv, "r")) != -1) {
        if (opt != 'r')
            goto usage;
        remote = 1;
    }
    if (argc - optind > 1) {
    usage:
        fprintf(stderr, "usage: login [-r] [NAME]      -r is for a terminal reached over the network,\n"
                        "                              where an account without a password is refused\n");
        return 2;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "login: only root can start a session; su changes user\n");
        return 1;
    }
    if (optind < argc)
        snprintf(name, sizeof name, "%s", argv[optind]);
    gethostname(host, sizeof host);
    openlog("login", 0, LOG_AUTH);

    for (int attempt = 0; attempt < TRIES; attempt++) {
        if (!name[0]) {
            printf("\n%s login: ", host);
            fflush(stdout);
            if (!fgets(name, sizeof name, stdin))
                return 1;
            name[strcspn(name, "\n")] = 0;
            if (!name[0]) {
                attempt--;
                continue;
            }
        }

        const struct passwd *pw = getpwnam(name);
        int known = pw && account_hash(name, hash, sizeof hash) == 0;
        int ok = known && !hash[0] && !remote;

        // the password is asked for even when there is no such account, so that the answer
        // does not tell which names exist
        if (!ok) {
            if (account_ask("Password: ", typed, sizeof typed) < 0)
                return 1;
            ok = known && account_check(hash, typed);
            memset(typed, 0, sizeof typed);
        }
        if (!ok) {
            // a name that is no user's may be a password typed too soon, and is not put in the log
            if (pw)
                syslog(LOG_WARNING, "%s refused on %s: wrong password", name, account_terminal());
            else
                syslog(LOG_WARNING, "refused on %s: no such user", account_terminal());
            // slows down whoever is guessing
            sleep(2);
            puts("Login incorrect");
            name[0] = 0;
            continue;
        }

        syslog(LOG_INFO, "%s logged in on %s", name, account_terminal());
        // the terminal is the user's for as long as the session lasts
        if (fchown(0, pw->pw_uid, pw->pw_gid) < 0 || fchmod(0, 0600) < 0)
            perror("login: the terminal");
        if (account_become(pw) < 0) {
            perror("login");
            return 1;
        }
        if (chdir(pw->pw_dir) < 0) {
            fprintf(stderr, "login: %s: %s; starting in /\n", pw->pw_dir, strerror(errno));
            if (chdir("/") < 0)
                return 1;
        }
        account_shell(pw, 1, account_environment(pw, term));
        return 1;
    }
    return 1;
}
