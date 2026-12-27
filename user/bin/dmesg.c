// dmesg: prints what the kernel has said since it started, or the last 8 KB of it; or says whether
// what it says from now on is shown on the console as well as logged.

#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <pimix/abi.h>

static int show_on_console(int on)
{
    int fd = open("/dev/kmsg", O_WRONLY);

    if (fd < 0 || ioctl(fd, PIMIX_KMSG_CONSOLE, on ? (void *)1 : NULL) < 0) {
        perror("dmesg: /dev/kmsg");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    char piece[256];
    size_t n;
    int on = -1, opt;

    while ((opt = getopt(argc, argv, "DE")) != -1) {
        if (opt == '?')
            optind = argc + 1;
        else
            on = opt == 'E';
    }
    if (optind != argc) {
        fprintf(stderr, "usage: dmesg          prints the kernel's messages\n"
                        "       dmesg -E       has them shown on the console as they come\n"
                        "       dmesg -D       has them only logged\n");
        return 2;
    }
    if (on >= 0)
        return show_on_console(on);

    FILE *in = fopen("/proc/kmsg", "r");

    if (!in) {
        perror("dmesg: /proc/kmsg");
        return 1;
    }
    while ((n = fread(piece, 1, sizeof piece, in)) > 0)
        fwrite(piece, 1, n, stdout);
    fclose(in);
    return 0;
}
