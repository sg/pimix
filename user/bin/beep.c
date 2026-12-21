// beep: plays a tone on the PicoCalc's speakers.
//
//   beep [-f HERTZ] [-l MILLISECONDS]      440 Hz for 200 ms unless told otherwise

#include <fcntl.h>
#include <pimix/abi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define RATE 22050

static int usage(void)
{
    fprintf(stderr, "usage: beep [-f HERTZ] [-l MILLISECONDS]\n");
    return 2;
}

// A sine wave near enough for a tone, from two parabolas: the place in the wave is 0 to 65535,
// and the result is -32767 to 32767.
static int wave(unsigned place)
{
    int x = (int)(place & 0x7fff);
    int half = (int)((int64_t)x * (0x8000 - x) * 32767 / (0x4000 * 0x4000));

    return place & 0x8000 ? -half : half;
}

int main(int argc, char **argv)
{
    long hertz = 440, ms = 200;
    int opt;

    while ((opt = getopt(argc, argv, "f:l:")) != -1) {
        char *end;
        long value = strtol(optarg, &end, 10);

        if (*end || value <= 0)
            return usage();
        if (opt == 'f')
            hertz = value;
        else if (opt == 'l')
            ms = value;
        else
            return usage();
    }
    if (optind < argc || hertz > RATE / 2 || ms > 60000)
        return usage();

    int fd = open("/dev/audio", O_WRONLY);
    struct pimix_audio_format format = { .rate = RATE, .bits = 16, .channels = 1 };

    if (fd < 0 || ioctl(fd, PIMIX_AUDIO_SETFMT, &format) < 0) {
        perror("beep: /dev/audio");
        return 1;
    }

    long total = ms * RATE / 1000, edge = RATE / 200;
    unsigned place = 0, step = (unsigned)(hertz * 65536 / RATE);
    int16_t samples[512];

    for (long i = 0; i < total;) {
        size_t n = 0;

        for (; n < sizeof samples / sizeof *samples && i < total; n++, i++) {
            int level = wave(place) / 2;

            // the first and last 5 ms rise and fall, or the tone would begin and end with a click
            if (i < edge)
                level = (int)(level * i / edge);
            if (total - i < edge)
                level = (int)(level * (total - i) / edge);
            samples[n] = (int16_t)level;
            place = (place + step) & 0xffff;
        }
        if (write(fd, samples, n * sizeof *samples) < 0) {
            perror("beep: /dev/audio");
            return 1;
        }
    }
    close(fd);
    return 0;
}
