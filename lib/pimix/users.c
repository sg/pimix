#define _DEFAULT_SOURCE
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stddef.h>

// These take the place of picolibc's, which leave errno set when the name or number is not
// in the file: POSIX has that mean that the search itself failed, and programs such as chown
// then stop where they would have gone on to read the name as a number.

static struct passwd user;
static struct group group;
static char user_text[256], group_text[512];

// Gives the entry, or NULL with errno as it was if there is none, or set for a failure.
static void *result(int err, void *entry, int errno_before)
{
    // what stopped the reading: the end of the file, or a failure
    if (!err && !entry)
        err = errno;
    // no file at all is a file without the entry
    if (entry || err == ENOENT) {
        errno = errno_before;
        return entry;
    }
    errno = err;
    return NULL;
}

struct passwd *getpwnam(const char *name)
{
    struct passwd *entry = NULL;
    int before = errno;

    return result(getpwnam_r(name, &user, user_text, sizeof user_text, &entry), entry, before);
}

struct passwd *getpwuid(uid_t uid)
{
    struct passwd *entry = NULL;
    int before = errno;

    return result(getpwuid_r(uid, &user, user_text, sizeof user_text, &entry), entry, before);
}

struct group *getgrnam(const char *name)
{
    struct group *entry = NULL;
    int before = errno;

    return result(getgrnam_r(name, &group, group_text, sizeof group_text, &entry), entry, before);
}

struct group *getgrgid(gid_t gid)
{
    struct group *entry = NULL;
    int before = errno;

    return result(getgrgid_r(gid, &group, group_text, sizeof group_text, &entry), entry, before);
}
