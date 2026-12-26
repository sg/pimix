// umount: takes a file system off the place it is mounted, once what was written to it is on
// its device.
//
//   umount DIRECTORY|DEVICE...
//   umount -a          everything but what the system itself runs from

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

#define MOUNTS    "/proc/mounts"
#define MOUNT_MAX 32

static char devices[MOUNT_MAX][128], dirs[MOUNT_MAX][128];
static int count;

static void read_mounts(void)
{
    FILE *f = fopen(MOUNTS, "r");

    while (f && count < MOUNT_MAX && fscanf(f, "%127s %127s %*s %*s %*d %*d", devices[count], dirs[count]) == 2)
        count++;
    if (f)
        fclose(f);
}

static int unmount(const char *dir)
{
    if (umount(dir) == 0)
        return 0;
    if (errno == EIO) {
        fprintf(stderr, "umount: %s: not all that was written there has reached the device (see dmesg)\n", dir);
        return 1;
    }
    fprintf(stderr, "umount: %s: %s\n", dir, errno == EINVAL ? "nothing is mounted there" : strerror(errno));
    return 1;
}

int main(int argc, char *argv[])
{
    int status = 0;

    if (argc < 2 || (argv[1][0] == '-' && strcmp(argv[1], "-a") != 0)) {
        fprintf(stderr, "usage: umount DIRECTORY|DEVICE...\n       umount -a\n");
        return 2;
    }
    read_mounts();
    if (strcmp(argv[1], "-a") == 0) {
        // the last mounted first, since it may be inside one mounted before it
        for (int i = count - 1; i >= 0; i--) {
            if (strcmp(dirs[i], "/") != 0 && strcmp(dirs[i], "/dev") != 0 && strcmp(dirs[i], "/proc") != 0)
                status |= unmount(dirs[i]);
        }
        return status;
    }
    for (int arg = 1; arg < argc; arg++) {
        const char *dir = argv[arg];

        // a device stands for the place it was mounted last
        for (int i = count - 1; i >= 0; i--) {
            if (strcmp(devices[i], argv[arg]) == 0 && strcmp(devices[i], "none") != 0) {
                dir = dirs[i];
                break;
            }
        }
        status |= unmount(dir);
    }
    return status;
}
