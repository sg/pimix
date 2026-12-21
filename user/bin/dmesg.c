// dmesg: prints what the kernel has said since it started, or the last 8 KB of it.

#include <stdio.h>

int main(void)
{
    FILE *in = fopen("/proc/kmsg", "r");
    char piece[256];
    size_t n;

    if (!in) {
        perror("dmesg: /proc/kmsg");
        return 1;
    }
    while ((n = fread(piece, 1, sizeof piece, in)) > 0)
        fwrite(piece, 1, n, stdout);
    fclose(in);
    return 0;
}
