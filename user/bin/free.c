// free: shows how much memory is in use.
//
//   free
//
// "Memory" is what programs and the files kept in memory are given theirs from; "largest" is
// the biggest single piece of it that is free, which is the limit for one program. Of what is
// in use, "kept" is what would be given up if it were needed: programs read from the card and
// not running now. "Kernel" is the SRAM that the kernel keeps its own records in.

#include <stdio.h>
#include <string.h>

static unsigned value(const char *text, const char *label)
{
    const char *at = strstr(text, label);
    unsigned kb = 0;

    if (at)
        sscanf(at + strlen(label), " %u", &kb);
    return kb;
}

int main(void)
{
    static char text[1024];
    FILE *in = fopen("/proc/meminfo", "r");
    size_t n = in ? fread(text, 1, sizeof text - 1, in) : 0;

    if (!in || !n) {
        perror("free: /proc/meminfo");
        return 1;
    }
    fclose(in);
    text[n] = 0;

    unsigned total = value(text, "MemTotal:"), left = value(text, "MemFree:");
    unsigned kernel = value(text, "KernelTotal:"), kernel_left = value(text, "KernelFree:");

    printf("          total    used    free largest    kept   cache\n");
    printf("Memory: %7u %7u %7u %7u %7u %7u\n", total, total - left, left, value(text, "MemLargest:"),
           value(text, "Programs:"), value(text, "Cached:"));
    printf("Kernel: %7u %7u %7u\n", kernel, kernel - kernel_left, kernel_left);
    return 0;
}
