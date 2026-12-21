// backlight: shows or sets how bright the PicoCalc's screen is, or with -k its keyboard.
//
//   backlight [-k]              prints the level, 0 to 255
//   backlight [-k] LEVEL        sets it

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *device = "/dev/backlight";
    char text[16];
    int opt;

    while ((opt = getopt(argc, argv, "k")) != -1) {
        if (opt != 'k')
            goto usage;
        device = "/dev/kbdlight";
    }
    if (argc - optind > 1)
        goto usage;

    if (optind == argc) {
        int fd = open(device, O_RDONLY);
        ssize_t n = fd < 0 ? -1 : read(fd, text, sizeof text);

        if (n < 0) {
            perror(device);
            return 1;
        }
        fwrite(text, 1, (size_t)n, stdout);
        return 0;
    }

    char *end;
    long level = strtol(argv[optind], &end, 10);

    if (end == argv[optind] || *end || level < 0 || level > 255)
        goto usage;

    int fd = open(device, O_WRONLY);
    int length = snprintf(text, sizeof text, "%ld\n", level);

    if (fd < 0 || write(fd, text, (size_t)length) < 0) {
        perror(device);
        return 1;
    }
    return 0;

usage:
    fprintf(stderr, "usage: backlight [-k] [LEVEL]      LEVEL is 0 to 255\n");
    return 2;
}
