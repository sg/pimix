// adduser: makes an account, with a group and a home directory of its own, and asks for
// its password.

#include <ctype.h>
#include <sys/stat.h>

#include "account.h"

#define FIRST_UID 1000
#define LAST_UID  59999

static int usage(void)
{
    fprintf(stderr, "usage: adduser NAME [GROUP...]      the groups are ones the user is put in besides\n"
                    "                                    their own, such as hw for the hardware\n");
    return 2;
}

static int failed(const char *what)
{
    if (errno == EEXIST)
        fprintf(stderr, "adduser: %s.new is there: another program is changing the file, or one was cut short\n", what);
    else
        fprintf(stderr, "adduser: %s: %s\n", what, strerror(errno));
    return 1;
}

int main(int argc, char **argv)
{
    char line[600], home[96];
    const char *name = argc > 1 ? argv[1] : "";
    unsigned uid = FIRST_UID;
    struct passwd *pw;

    if (argc < 2 || name[0] == '-')
        return usage();
    if (getuid() != 0) {
        fprintf(stderr, "adduser: only root makes accounts\n");
        return 1;
    }
    if (strlen(name) > 16 || !(islower((unsigned char)name[0]) || name[0] == '_')) {
        fprintf(stderr, "adduser: a name starts with a small letter and has at most 16 characters\n");
        return 1;
    }
    for (const char *p = name; *p; p++) {
        if (!islower((unsigned char)*p) && !isdigit((unsigned char)*p) && *p != '_' && *p != '-') {
            fprintf(stderr, "adduser: a name is made of small letters, digits, _ and -\n");
            return 1;
        }
    }
    if (getpwnam(name) || getgrnam(name)) {
        fprintf(stderr, "adduser: there is already a user or a group called %s\n", name);
        return 1;
    }
    for (int i = 2; i < argc; i++) {
        if (!getgrnam(argv[i])) {
            fprintf(stderr, "adduser: there is no group %s\n", argv[i]);
            return 1;
        }
    }
    // the number after the highest in use, so that one given up is not handed to someone
    // else along with the files it still owns
    setpwent();
    while ((pw = getpwent()) != NULL) {
        if (pw->pw_uid >= uid && pw->pw_uid <= LAST_UID)
            uid = pw->pw_uid + 1;
    }
    endpwent();
    if (uid > LAST_UID) {
        fprintf(stderr, "adduser: no number is left for a new user\n");
        return 1;
    }

    snprintf(home, sizeof home, "/home/%s", name);
    snprintf(line, sizeof line, "%s:x:%u:%u::%s:/bin/sh", name, uid, uid, home);
    if (account_set_line("/etc/passwd", 0644, name, line) < 0)
        return failed("/etc/passwd");
    snprintf(line, sizeof line, "%s:x:%u:", name, uid);
    if (account_set_line("/etc/group", 0644, name, line) < 0)
        return failed("/etc/group");
    // locked until passwd, below, has been given a password for it
    snprintf(line, sizeof line, "%s:*", name);
    if (account_set_line(SHADOW, 0600, name, line) < 0)
        return failed(SHADOW);

    for (int i = 2; i < argc; i++) {
        const struct group *gr = getgrnam(argv[i]);
        int at;

        if (!gr)
            continue;
        at = snprintf(line, sizeof line, "%s:x:%u:", gr->gr_name, (unsigned)gr->gr_gid);
        for (char **member = gr->gr_mem; member && *member; member++)
            at += snprintf(line + at, sizeof line - (size_t)at, "%s,", *member);
        snprintf(line + at, sizeof line - (size_t)at, "%s", name);
        if (account_set_line("/etc/group", 0644, argv[i], line) < 0)
            return failed("/etc/group");
    }

    if (mkdir(home, 0755) < 0 && errno != EEXIST)
        fprintf(stderr, "adduser: %s: %s\n", home, strerror(errno));
    else if (chown(home, uid, uid) < 0)
        fprintf(stderr, "adduser: %s: %s\n", home, strerror(errno));
    printf("%s is user %u, with %s for a home\n", name, uid, home);
    execl("/bin/passwd", "passwd", name, (char *)NULL);
    perror("adduser: /bin/passwd");
    return 1;
}
