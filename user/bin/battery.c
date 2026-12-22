// battery: prints the PicoCalc's charge and the voltage that reaches the processor's board.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Reads a device's one line into text, without the end of the line; returns 0, or -1.
static int line(const char *device, char *text, size_t size)
{
    int fd = open(device, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, text, size - 1);

    if (fd >= 0)
        close(fd);
    if (n < 0)
        return -1;
    text[n] = 0;
    text[strcspn(text, "\n")] = 0;
    return 0;
}

int main(void)
{
    char charge[32], supply[16];
    int status = 0;

    if (line("/dev/battery", charge, sizeof charge) == 0) {
        char *state = strchr(charge, ' ');

        if (state)
            *state++ = 0;
        printf("battery: %s%%%s%s\n", charge, state ? ", " : "", state ? state : "");
    } else {
        perror("battery: /dev/battery");
        status = 1;
    }
    if (line("/dev/adc/vsys", supply, sizeof supply) == 0) {
        long mv = atol(supply);

        printf("supply:  %ld.%02ld V\n", mv / 1000, mv % 1000 / 10);
    } else if (errno != ENOENT) {
        // not every board can measure it
        perror("battery: /dev/adc/vsys");
        status = 1;
    }
    return status;
}
