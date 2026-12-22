// gpio: reads and sets the pins of the PicoCalc's header.
//
//   gpio                               every pin: what it is set to and its level
//   gpio PIN                           the pin's level, 0 or 1
//   gpio PIN in|up|down                an input: plain, or pulled up or down
//   gpio PIN out|0|1                   an output, at the level it last had or the one given
//   gpio PIN wait rise|fall|change [SECONDS]
//                                      waits for the pin to change, for ever if no time is
//                                      given, and prints its level; exit status 1 if the
//                                      time runs out, and 2 for any failure
//
// The pins are 2, 3, 4, 5, 21 and 28. One stays as it was set after the command ends; "in"
// gives it up for another use.

#include <errno.h>
#include <fcntl.h>
#include <pimix/abi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int usage(void)
{
    fprintf(stderr, "usage: gpio [PIN [in|up|down|out|0|1]]\n"
                    "       gpio PIN wait rise|fall|change [SECONDS]\n");
    return 2;
}

static int list(void)
{
    FILE *in = fopen("/proc/gpio", "r");
    char line[64], mode[16];
    unsigned pin;
    int level;

    if (!in) {
        perror("gpio: /proc/gpio");
        return 2;
    }
    printf("PIN  SET   LEVEL\n");
    while (fgets(line, sizeof line, in)) {
        int n = sscanf(line, "%u %15s %d", &pin, mode, &level);

        if (n == 3)
            printf("%3u  %-5s %d\n", pin, mode, level);
        else if (n == 2 && strcmp(mode, "free") == 0)
            printf("%3u  -\n", pin);
        else if (n == 2)
            printf("%3u  used by %s\n", pin, mode);
    }
    fclose(in);
    return 0;
}

int main(int argc, char *argv[])
{
    char path[32], text[4];
    char *end;
    int fd;

    if (argc == 1)
        return list();
    if (argc > 5 || !*argv[1] || (strtoul(argv[1], &end, 10), *end))
        return usage();
    snprintf(path, sizeof path, "/dev/gpio/%s", argv[1]);
    fd = open(path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "gpio: pin %s: %s\n", argv[1],
                errno == ENOENT ? "not a pin of the header" : errno == EBUSY ? "in use for something else" : strerror(errno));
        return 2;
    }

    if (argc == 2) {
        if (read(fd, text, sizeof text) < 1) {
            perror("gpio");
            return 2;
        }
        printf("%c\n", text[0]);
        return 0;
    }
    if (strcmp(argv[2], "wait") == 0) {
        struct pimix_gpio_wait w = { 0 };

        if (argc < 4)
            return usage();
        if (strcmp(argv[3], "rise") == 0)
            w.edges = PIMIX_GPIO_RISE;
        else if (strcmp(argv[3], "fall") == 0)
            w.edges = PIMIX_GPIO_FALL;
        else if (strcmp(argv[3], "change") == 0)
            w.edges = PIMIX_GPIO_RISE | PIMIX_GPIO_FALL;
        else
            return usage();
        if (argc == 5) {
            double seconds = strtod(argv[4], &end);

            if (end == argv[4] || *end || seconds <= 0 || seconds > 4000000)
                return usage();
            w.timeout_ms = (uint32_t)(seconds * 1000 + 0.5);
            if (!w.timeout_ms)
                w.timeout_ms = 1;
        }
        if (ioctl(fd, PIMIX_GPIOWAIT, &w) < 0) {
            if (errno == ETIMEDOUT)
                return 1;
            perror("gpio");
            return 2;
        }
        printf("%u\n", (unsigned)w.level);
        return 0;
    }
    if (argc != 3)
        return usage();
    if (write(fd, argv[2], strlen(argv[2])) < 0) {
        if (errno == EINVAL)
            return usage();
        perror("gpio");
        return 2;
    }
    return 0;
}
