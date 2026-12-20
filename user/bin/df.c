// df: how much room each file system has.
//
//   df [-h] [FILE...]     -h gives sizes with a unit in place of a count of kilobytes
//
// With no file, every file system that has blocks of its own is listed.

// for realpath()
#define _XOPEN_SOURCE 700

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

#define MOUNTS "/proc/mounts"

static int human;

static void size(char *out, size_t n, unsigned long long kilobytes)
{
    static const char units[] = "KMGT";
    unsigned long long value = kilobytes * 10;
    int unit = 0;

    if (!human) {
        snprintf(out, n, "%llu", kilobytes);
        return;
    }
    while (value >= 10240 && units[unit + 1]) {
        value = (value + 512) / 1024;
        unit++;
    }
    if (value < 100 && unit)
        snprintf(out, n, "%llu.%llu%c", value / 10, value % 10, units[unit]);
    else
        snprintf(out, n, "%llu%c", (value + 5) / 10, units[unit]);
}

static int show(const char *device, const char *dir, int always)
{
    struct statfs st;
    char total[24], used[24], avail[24];

    if (statfs(dir, &st) < 0) {
        fprintf(stderr, "df: %s: %s\n", dir, strerror(errno));
        return 1;
    }
    if (!st.f_blocks && !always)
        return 0;
    unsigned long long unit = st.f_bsize, blocks = st.f_blocks * unit / 1024;
    unsigned long long in_use = (st.f_blocks - st.f_bfree) * unit / 1024, left = st.f_bavail * unit / 1024;

    size(total, sizeof total, blocks);
    size(used, sizeof used, in_use);
    size(avail, sizeof avail, left);
    printf("%-12s %9s %9s %9s %3u%% %s\n", device, total, used, avail,
           in_use + left ? (unsigned)((in_use * 100 + in_use + left - 1) / (in_use + left)) : 0, dir);
    return 0;
}

// The file system a file is on is the one mounted at the longest directory that begins the
// file's full path.
static int show_for(const char *file)
{
    char path[512], device[128], dir[128], type[32], best_device[128] = "", best_dir[128] = "";
    FILE *f;

    if (!realpath(file, path)) {
        fprintf(stderr, "df: %s: %s\n", file, strerror(errno));
        return 1;
    }
    f = fopen(MOUNTS, "r");
    while (f && fscanf(f, "%127s %127s %31s %*s %*d %*d", device, dir, type) == 3) {
        size_t n = strlen(dir);

        if (strncmp(path, dir, n) == 0 && (n == 1 || path[n] == '/' || !path[n]) && n >= strlen(best_dir)) {
            strcpy(best_dir, dir);
            strcpy(best_device, device);
        }
    }
    if (f)
        fclose(f);
    return show(best_device[0] ? best_device : "?", best_dir[0] ? best_dir : path, 1);
}

int main(int argc, char *argv[])
{
    char device[128], dir[128], options[64];
    int status = 0, c;
    FILE *f;

    while ((c = getopt(argc, argv, "hk")) != -1) {
        if (c == 'h') {
            human = 1;
        } else if (c != 'k') {
            fprintf(stderr, "usage: df [-h] [FILE...]\n");
            return 2;
        }
    }
    printf("%-12s %9s %9s %9s %4s %s\n", "Filesystem", human ? "Size" : "1K-blocks", "Used", "Available", "Use%",
           "Mounted on");
    if (optind < argc) {
        for (int i = optind; i < argc; i++)
            status |= show_for(argv[i]);
        return status;
    }
    f = fopen(MOUNTS, "r");
    if (!f) {
        fprintf(stderr, "df: %s: %s\n", MOUNTS, strerror(errno));
        return 1;
    }
    while (fscanf(f, "%127s %127s %*s %63s %*d %*d", device, dir, options) == 3) {
        // a directory mounted a second time is the file system it belongs to over again
        if (strcmp(options, "bind") != 0)
            status |= show(device, dir, 0);
    }
    fclose(f);
    return status;
}
