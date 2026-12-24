// su: starts a shell as another user, root unless one is given, after asking for that
// user's password. Its file has the set-user-id bit, which is what lets it change user.

#include <errno.h>

#include "account.h"

int main(int argc, char **argv)
{
    const char *name = "root";
    char typed[128], hash[HASH_MAX];
    int as_login = 0, at = 1;

    if (at < argc && (!strcmp(argv[at], "-") || !strcmp(argv[at], "-l"))) {
        as_login = 1;
        at++;
    }
    if (argc - at > 1 || (at < argc && argv[at][0] == '-')) {
        fprintf(stderr, "usage: su [-] [NAME]      root if no name is given; with - the shell starts\n"
                        "                          as it does when NAME logs in\n");
        return 2;
    }
    if (at < argc)
        name = argv[at];
    if (geteuid() != 0) {
        fprintf(stderr, "su: /bin/su has lost its set-user-id bit, without which it can change nothing\n");
        return 1;
    }

    const struct passwd *pw = getpwuid(getuid());
    char from[32];

    snprintf(from, sizeof from, "%s", pw ? pw->pw_name : "an unknown user");
    openlog("su", 0, LOG_AUTH);
    pw = getpwnam(name);

    if (!pw) {
        fprintf(stderr, "su: there is no user %s\n", name);
        return 1;
    }
    if (getuid() != 0) {
        // An account without a password is open only at a terminal's login prompt: here it
        // would let every user in.
        if (account_hash(name, hash, sizeof hash) < 0 || !hash[0]) {
            syslog(LOG_WARNING, "%s refused as %s on %s: no password is set", from, name, account_terminal());
            fprintf(stderr, "su: %s has no password, so nobody else can become %s\n", name, name);
            return 1;
        }
        if (account_ask("Password: ", typed, sizeof typed) < 0)
            return 1;
        if (!account_check(hash, typed)) {
            syslog(LOG_WARNING, "%s refused as %s on %s: wrong password", from, name, account_terminal());
            sleep(2);
            fprintf(stderr, "su: that is not the password of %s\n", name);
            return 1;
        }
        memset(typed, 0, sizeof typed);
    }
    syslog(LOG_INFO, "%s became %s on %s", from, name, account_terminal());
    if (account_become(pw) < 0) {
        perror("su");
        return 1;
    }
    if (as_login) {
        if (chdir(pw->pw_dir) < 0)
            fprintf(stderr, "su: %s: %s\n", pw->pw_dir, strerror(errno));
        account_shell(pw, 1, account_environment(pw, getenv("TERM")));
        return 1;
    }
    setenv("HOME", pw->pw_dir, 1);
    setenv("USER", pw->pw_name, 1);
    setenv("LOGNAME", pw->pw_name, 1);
    setenv("SHELL", pw->pw_shell, 1);

    extern char **environ;

    account_shell(pw, 0, environ);
    return 1;
}
