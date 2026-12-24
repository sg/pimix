// passwd: changes a password. Its file has the set-user-id bit, since only root can write
// /etc/shadow; it lets each user change their own, and root anyone's.

#include <signal.h>

#include "account.h"

static int usage(void)
{
    fprintf(stderr, "usage: passwd [NAME]      changes the password: your own, or as root anyone's\n"
                    "       passwd -d NAME     as root: takes the password away, which leaves the\n"
                    "                          account open at a terminal's login prompt and nowhere else\n"
                    "       passwd -l NAME     as root: locks the account, so that no password opens it\n");
    return 2;
}

// Characters for a salt from the kernel's random numbers.
static int salt(char *out, size_t n)
{
    static const char set[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    FILE *f = fopen("/dev/urandom", "r");

    if (!f || fread(out, 1, n, f) != n) {
        perror("passwd: /dev/urandom");
        return -1;
    }
    fclose(f);
    for (size_t i = 0; i < n; i++)
        out[i] = set[(unsigned char)out[i] % 64];
    out[n] = 0;
    return 0;
}

int main(int argc, char **argv)
{
    char name[64], hash[HASH_MAX] = "", typed[128], again[128], grains[17], line[HASH_MAX + 80];
    const struct passwd *me = getpwuid(getuid());
    const char *kept = NULL;
    char by[32];
    int opt, how = 0;

    snprintf(by, sizeof by, "%s", me ? me->pw_name : "an unknown user");
    while ((opt = getopt(argc, argv, "dl")) != -1) {
        if (opt == '?' || how)
            return usage();
        how = opt;
    }
    if (argc - optind > 1 || (how && argc - optind != 1))
        return usage();
    if (geteuid() != 0) {
        fprintf(stderr, "passwd: /bin/passwd has lost its set-user-id bit, without which it can change nothing\n");
        return 1;
    }
    if (optind < argc)
        snprintf(name, sizeof name, "%s", argv[optind]);
    else if (me)
        snprintf(name, sizeof name, "%s", me->pw_name);
    else
        return usage();
    if (getuid() != 0 && (how || !me || strcmp(name, me->pw_name))) {
        fprintf(stderr, "passwd: only root changes the password of another user\n");
        return 1;
    }
    if (!getpwnam(name)) {
        fprintf(stderr, "passwd: there is no user %s\n", name);
        return 1;
    }
    account_hash(name, hash, sizeof hash);
    openlog("passwd", 0, LOG_AUTH);

    if (how == 'd') {
        kept = "";
    } else if (how == 'l') {
        kept = "*";
    } else {
        // whoever sits down at a terminal left logged in must not be able to change its password
        if (getuid() != 0 && hash[0]) {
            if (account_ask("Current password: ", typed, sizeof typed) < 0)
                return 1;
            if (!account_check(hash, typed)) {
                syslog(LOG_WARNING, "%s refused on %s: wrong password", name, account_terminal());
                sleep(2);
                fprintf(stderr, "passwd: that is not the password\n");
                return 1;
            }
        }
        if (account_ask("New password: ", typed, sizeof typed) < 0 || account_ask("Again: ", again, sizeof again) < 0)
            return 1;
        if (strcmp(typed, again)) {
            fprintf(stderr, "passwd: the two are not the same; nothing is changed\n");
            return 1;
        }
        if (!typed[0]) {
            fprintf(stderr, "passwd: a password cannot be empty; nothing is changed\n");
            return 1;
        }
        if (salt(grains, sizeof grains - 1) < 0)
            return 1;
        snprintf(line, sizeof line, "$pbkdf2-sha256$%d$%s$", CRYPT_ROUNDS, grains);
        kept = crypt(typed, line);
        if (!kept)
            return 1;
    }

    // from here to the end nothing may stop the program with the file half made
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    snprintf(line, sizeof line, "%s:%s", name, kept);
    if (account_set_line(SHADOW, 0600, name, line) < 0) {
        if (errno == EEXIST)
            fprintf(stderr, "passwd: %s.new is there: another passwd is running, or one was cut short and left it\n", SHADOW);
        else
            perror("passwd: " SHADOW);
        return 1;
    }
    syslog(LOG_NOTICE, how == 'd' ? "%s has no password now, by %s" : how == 'l' ? "%s is locked, by %s" : "the password of %s is changed, by %s",
           name, by);
    printf(how == 'd' ? "%s has no password now\n" : how == 'l' ? "%s is locked\n" : "the password of %s is changed\n", name);
    return 0;
}
