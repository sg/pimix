// id: who the process is.

#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <unistd.h>

static void show(const char *label, unsigned number, const char *name)
{
    printf(name ? "%s%u(%s)" : "%s%u", label, number, name);
}

static const char *user(uid_t uid)
{
    const struct passwd *pw = getpwuid(uid);

    return pw ? pw->pw_name : NULL;
}

static const char *group(gid_t gid)
{
    const struct group *gr = getgrgid(gid);

    return gr ? gr->gr_name : NULL;
}

int main(int argc, char **argv)
{
    gid_t groups[16];
    int count = getgroups(16, groups), opt, what = 0, names = 0;

    while ((opt = getopt(argc, argv, "ugGn")) != -1) {
        if (opt == 'n') {
            names = 1;
        } else if (opt == '?' || what) {
            fprintf(stderr, "usage: id [-u | -g | -G] [-n]      one number, or all the groups; -n for names\n");
            return 2;
        } else {
            what = opt;
        }
    }
    if (count < 0)
        count = 0;
    if (what == 'u' || what == 'g') {
        const char *name = what == 'u' ? user(geteuid()) : group(getegid());

        if (names && name)
            puts(name);
        else
            printf("%u\n", what == 'u' ? (unsigned)geteuid() : (unsigned)getegid());
        return 0;
    }
    if (what == 'G') {
        for (int i = -1; i < count; i++) {
            gid_t gid = i < 0 ? getegid() : groups[i];

            if (names && group(gid))
                printf("%s%s", i < 0 ? "" : " ", group(gid));
            else
                printf("%s%u", i < 0 ? "" : " ", (unsigned)gid);
        }
        putchar('\n');
        return 0;
    }
    show("uid=", (unsigned)getuid(), user(getuid()));
    show(" gid=", (unsigned)getgid(), group(getgid()));
    // shown only inside a set-user-id or set-group-id program
    if (geteuid() != getuid())
        show(" euid=", (unsigned)geteuid(), user(geteuid()));
    if (getegid() != getgid())
        show(" egid=", (unsigned)getegid(), group(getegid()));
    show(" groups=", (unsigned)getgid(), group(getgid()));
    for (int i = 0; i < count; i++)
        show(",", (unsigned)groups[i], group(groups[i]));
    putchar('\n');
    return 0;
}
