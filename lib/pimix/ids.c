#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include "sys.h"

uid_t getuid(void)
{
    return (uid_t)__sys_getuid();
}

uid_t geteuid(void)
{
    return (uid_t)__sys_geteuid();
}

gid_t getgid(void)
{
    return (gid_t)__sys_getgid();
}

gid_t getegid(void)
{
    return (gid_t)__sys_getegid();
}

int setuid(uid_t uid)
{
    return (int)__result(__sys_setuid(uid));
}

int setgid(gid_t gid)
{
    return (int)__result(__sys_setgid(gid));
}

int setresuid(uid_t real, uid_t effective, uid_t saved)
{
    return (int)__result(__sys_setresuid(real, effective, saved));
}

int setresgid(gid_t real, gid_t effective, gid_t saved)
{
    return (int)__result(__sys_setresgid(real, effective, saved));
}

int seteuid(uid_t uid)
{
    return setresuid((uid_t)-1, uid, (uid_t)-1);
}

int setegid(gid_t gid)
{
    return setresgid((gid_t)-1, gid, (gid_t)-1);
}

int setgroups(int count, const gid_t *groups)
{
    return (int)__result(__sys_setgroups((unsigned)count, (const uint32_t *)groups));
}

int getgroups(int room, gid_t groups[])
{
    return (int)__result(__sys_getgroups((unsigned)room, (uint32_t *)groups));
}

// Puts the process in every group that /etc/group lists the user in, besides the one given.
int initgroups(const char *user, gid_t group)
{
    gid_t groups[8];
    size_t count = 0, len = strlen(user);
    FILE *f = fopen("/etc/group", "r");
    char line[512];

    while (f && fgets(line, sizeof line, f)) {
        // name:password:number:member,member
        char *number = strchr(line, ':'), *members;

        if (!number || !(number = strchr(number + 1, ':')) || !(members = strchr(number + 1, ':')))
            continue;
        gid_t gid = (gid_t)strtoul(number + 1, NULL, 10);

        for (char *m = strtok(members + 1, ",\n"); m; m = strtok(NULL, ",\n")) {
            if (strlen(m) == len && !strcmp(m, user) && gid != group && count < sizeof groups / sizeof groups[0])
                groups[count++] = gid;
        }
    }
    if (f)
        fclose(f);
    return setgroups((int)count, groups);
}
