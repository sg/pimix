// mount: puts a file system, or a directory, at a place in the tree of files.
//
//   mount                               lists what is mounted
//   mount -a                            mounts everything in /etc/fstab not marked noauto
//   mount [-r] [-t TYPE] [-o OPTIONS] DEVICE DIRECTORY
//   mount [-o OPTIONS] DEVICE|DIRECTORY  the rest is taken from /etc/fstab
//
// OPTIONS are separated by commas: ro, rw, bind (DEVICE is then a directory, which also
// appears at DIRECTORY), remount (changes ro or rw of what is mounted at DIRECTORY), and in
// /etc/fstab noauto, nofail (say nothing if the device or directory is not there) and marked
// (only if the card that the directory is on says in its file .pimix that it is to be used).
// A line of /etc/fstab is: device, directory, type, options; "auto" as the type has the kind
// of file system found out.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

#include "card.h"

#define FSTAB  "/etc/fstab"
#define MOUNTS "/proc/mounts"

struct options {
    unsigned long flags;
    int noauto;
    int nofail;
    int marked;
    // what is left for the file system itself
    char rest[128];
};

static void parse_options(const char *text, struct options *o)
{
    char copy[256], *save = NULL;

    snprintf(copy, sizeof copy, "%s", text);
    for (char *word = strtok_r(copy, ",", &save); word; word = strtok_r(NULL, ",", &save)) {
        if (strcmp(word, "ro") == 0)
            o->flags |= MS_RDONLY;
        else if (strcmp(word, "rw") == 0)
            o->flags &= ~(unsigned long)MS_RDONLY;
        else if (strcmp(word, "bind") == 0)
            o->flags |= MS_BIND;
        else if (strcmp(word, "remount") == 0)
            o->flags |= MS_REMOUNT;
        else if (strcmp(word, "noauto") == 0)
            o->noauto = 1;
        else if (strcmp(word, "nofail") == 0)
            o->nofail = 1;
        else if (strcmp(word, "marked") == 0)
            o->marked = 1;
        else if (strcmp(word, "defaults") != 0 && strcmp(word, "auto") != 0)
            snprintf(o->rest + strlen(o->rest), sizeof o->rest - strlen(o->rest), "%s%s", o->rest[0] ? "," : "", word);
    }
}

static int do_mount(const char *device, const char *dir, const char *type, const struct options *o)
{
    if (type && (strcmp(type, "auto") == 0 || strcmp(type, "none") == 0))
        type = NULL;
    if (mount(device, dir, type, o->flags, o->rest[0] ? o->rest : NULL) == 0)
        return 0;
    // a card that is not in, or a directory that only a card has
    if (o->nofail && (errno == ENXIO || errno == ENOENT))
        return 0;
    if (errno == EINVAL && !(o->flags & (MS_BIND | MS_REMOUNT)))
        fprintf(stderr, "mount: %s: no file system that Pimix knows was found\n", device);
    else if (errno == ENODEV)
        fprintf(stderr, "mount: %s: no such kind of file system\n", type);
    else
        // the kernel logs which feature of a file system it was that it does not have
        fprintf(stderr, "mount: %s on %s: %s%s\n", device, dir, strerror(errno),
                errno == ENOTSUP || errno == EROFS ? " (see dmesg)" : "");
    return 1;
}

// Whether this device, or bound directory, is already mounted on this directory.
static int mounted(const char *device, const char *dir)
{
    FILE *f = fopen(MOUNTS, "r");
    char have_device[128], have_dir[128];
    int found = 0;

    if (!f)
        return 0;
    while (!found && fscanf(f, "%127s %127s %*s %*s %*d %*d", have_device, have_dir) == 2)
        found = strcmp(have_device, device) == 0 && strcmp(have_dir, dir) == 0;
    fclose(f);
    return found;
}

// Whether the card means a directory at its top, such as /mnt/sd/etc, to take the place of the
// firmware's. An ext2 partition from some other system may have directories of the same names.
static int is_meant(const char *directory)
{
    const char *name = strrchr(directory, '/');
    char at[128];
    struct card card;

    if (!name)
        return 0;
    snprintf(at, sizeof at, "%.*s", (int)(name - directory), directory);
    card_read(at, &card);
    if (!card.marked)
        return card_familiar(at);
    for (int i = 0; i < DIRECTORIES; i++) {
        if (!strcmp(name + 1, card_directory[i]))
            return card.whose[i] == CARD;
    }
    return 1;
}

// Mounts the lines of /etc/fstab: all of them, or the one whose device or directory is `only`.
static int from_fstab(const char *only, const char *extra)
{
    FILE *f = fopen(FSTAB, "r");
    char line[512];
    int status = 0, found = 0;

    if (!f) {
        fprintf(stderr, "mount: %s: %s\n", FSTAB, strerror(errno));
        return 1;
    }
    while (fgets(line, sizeof line, f)) {
        char device[128], dir[128], type[32] = "auto", text[128] = "defaults";
        struct options o = { 0 };

        if (line[strspn(line, " \t")] == '#' || sscanf(line, "%127s %127s %31s %127s", device, dir, type, text) < 2)
            continue;
        if (only && strcmp(only, device) != 0 && strcmp(only, dir) != 0)
            continue;
        parse_options(text, &o);
        if (extra)
            parse_options(extra, &o);
        // "mount -a" a second time adds what has come since the first and repeats nothing
        if (!only && (o.noauto || mounted(device, dir)))
            continue;
        found = 1;
        if (o.marked && !is_meant(device)) {
            if (only && access(device, F_OK) == 0) {
                fprintf(stderr, "mount: %s: the card is not set up for it; see cardsetup\n", device);
                status = 1;
            }
            continue;
        }
        status |= do_mount(device, dir, type, &o);
    }
    fclose(f);
    if (only && !found) {
        fprintf(stderr, "mount: %s is not in %s\n", only, FSTAB);
        return 1;
    }
    return status;
}

static int list(void)
{
    FILE *f = fopen(MOUNTS, "r");
    char device[128], dir[128], type[32], text[64];

    if (!f) {
        fprintf(stderr, "mount: %s: %s\n", MOUNTS, strerror(errno));
        return 1;
    }
    while (fscanf(f, "%127s %127s %31s %63s %*d %*d", device, dir, type, text) == 4)
        printf("%s on %s type %s (%s)\n", device, dir, type, text);
    fclose(f);
    return 0;
}

static int usage(void)
{
    fprintf(stderr, "usage: mount [-r] [-t TYPE] [-o OPTIONS] DEVICE DIRECTORY\n"
                    "       mount [-o OPTIONS] DEVICE|DIRECTORY\n"
                    "       mount -a\n"
                    "       mount\n");
    return 2;
}

int main(int argc, char *argv[])
{
    const char *type = NULL, *text = NULL;
    char combined[256];
    int all = 0, readonly = 0, c;

    while ((c = getopt(argc, argv, "art:o:")) != -1) {
        switch (c) {
        case 'a': all = 1; break;
        case 'r': readonly = 1; break;
        case 't': type = optarg; break;
        case 'o': text = optarg; break;
        default: return usage();
        }
    }
    argc -= optind;
    argv += optind;
    // -r is ro after whatever -o gives, in every form of the command
    if (readonly) {
        snprintf(combined, sizeof combined, "%s%sro", text ? text : "", text ? "," : "");
        text = combined;
    }
    if (all)
        return argc ? usage() : from_fstab(NULL, NULL);
    if (argc == 0)
        return list();
    if (argc == 1) {
        if (text && strstr(text, "remount")) {
            struct options o = { 0 };

            parse_options(text, &o);
            return do_mount("none", argv[0], NULL, &o);
        }
        return from_fstab(argv[0], text);
    }
    if (argc != 2)
        return usage();

    struct options o = { 0 };
    if (text)
        parse_options(text, &o);
    return do_mount(argv[0], argv[1], type, &o);
}
