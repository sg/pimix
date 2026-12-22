// play: plays sound files on the PicoCalc's speakers.
//
//   play FILE.wav ...                           WAV files that are not compressed
//   play -r RATE [-b 8|16] [-c 1|2] FILE ...    files that are only samples
//
// With - for a file, or no file, the sound is read from the standard input.

#include <errno.h>
#include <fcntl.h>
#include <pimix/abi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int audio;

static int usage(void)
{
    fprintf(stderr, "usage: play [-r RATE] [-b 8|16] [-c 1|2] [FILE ...]\n");
    return 2;
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

// Reads all of n bytes unless the file ends first; returns how many were read, or -1.
static long read_all(int fd, void *buf, size_t n)
{
    size_t got = 0;

    while (got < n) {
        ssize_t r = read(fd, (char *)buf + got, n - got);

        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (!r)
            break;
        got += (size_t)r;
    }
    return (long)got;
}

static int skip(int fd, uint32_t n)
{
    char gone[256];

    while (n) {
        long r = read_all(fd, gone, n < sizeof gone ? n : sizeof gone);

        if (r <= 0)
            return -1;
        n -= (uint32_t)r;
    }
    return 0;
}

// Reads a WAV file as far as its samples; returns how many bytes of them there are, or -1
// with a message printed.
static long long wav_header(int fd, const char *name, struct pimix_audio_format *format)
{
    uint8_t head[12], chunk[8], fmt[40];
    int have_format = 0;

    if (read_all(fd, head, sizeof head) != sizeof head || memcmp(head, "RIFF", 4) || memcmp(head + 8, "WAVE", 4)) {
        fprintf(stderr, "play: %s: not a WAV file; give -r RATE to play it as samples\n", name);
        return -1;
    }
    for (;;) {
        if (read_all(fd, chunk, sizeof chunk) != sizeof chunk) {
            fprintf(stderr, "play: %s: no samples in the file\n", name);
            return -1;
        }

        uint32_t size = get32(chunk + 4);

        if (!memcmp(chunk, "fmt ", 4) && size >= 16) {
            if (read_all(fd, fmt, 16) != 16)
                return -1;
            size -= 16;

            unsigned kind = fmt[0] | fmt[1] << 8;

            // 0xfffe has the kind of samples further on, in the first two bytes of a GUID
            if (kind == 0xfffe) {
                if (size < 24 || read_all(fd, fmt + 16, 24) != 24) {
                    fprintf(stderr, "play: %s: the description of the samples is cut short\n", name);
                    return -1;
                }
                size -= 24;
                kind = fmt[32] | fmt[33] << 8;
            }
            if (kind == 3) {
                fprintf(stderr, "play: %s: the samples are floating-point numbers, which play cannot play\n", name);
                return -1;
            }
            if (kind != 1) {
                fprintf(stderr, "play: %s: compressed (kind %u), which play cannot undo\n", name, kind);
                return -1;
            }
            format->channels = fmt[2] | fmt[3] << 8;
            format->rate = get32(fmt + 4);
            format->bits = fmt[14] | fmt[15] << 8;
            have_format = 1;
        } else if (!memcmp(chunk, "data", 4)) {
            if (!have_format) {
                fprintf(stderr, "play: %s: samples before their description\n", name);
                return -1;
            }
            return size;
        }
        // a chunk of odd length has a byte after it to make it even
        if (skip(fd, size + (size & 1)) < 0) {
            fprintf(stderr, "play: %s: no samples in the file\n", name);
            return -1;
        }
    }
}

static int play(const char *name, const struct pimix_audio_format *given)
{
    int fd = strcmp(name, "-") ? open(name, O_RDONLY) : 0;
    struct pimix_audio_format format = *given;
    long long left = -1;
    static char buf[4096];
    int status = 0;

    if (fd < 0) {
        fprintf(stderr, "play: %s: %s\n", name, strerror(errno));
        return 1;
    }
    if (!format.rate && (left = wav_header(fd, name, &format)) < 0) {
        status = 1;
    } else if (ioctl(audio, PIMIX_AUDIO_SETFMT, &format) < 0) {
        fprintf(stderr, "play: %s: %u samples a second of %u bits on %u channels cannot be played\n", name,
                (unsigned)format.rate, (unsigned)format.bits, (unsigned)format.channels);
        status = 1;
    }
    while (!status && left) {
        size_t want = left < 0 || left > (long long)sizeof buf ? sizeof buf : (size_t)left;
        long got = read_all(fd, buf, want);

        if (got <= 0)
            break;
        if (left > 0)
            left -= got;
        for (long done = 0; done < got;) {
            ssize_t put = write(audio, buf + done, (size_t)(got - done));

            if (put < 0) {
                perror("play: /dev/audio");
                status = 1;
                break;
            }
            done += put;
        }
    }
    if (fd)
        close(fd);
    return status;
}

int main(int argc, char **argv)
{
    struct pimix_audio_format given = { .rate = 0, .bits = 16, .channels = 1 };
    int opt, status = 0, shape = 0;

    while ((opt = getopt(argc, argv, "r:b:c:")) != -1) {
        char *end;
        long value = strtol(optarg, &end, 10);

        if (*end || value <= 0)
            return usage();
        if (opt == 'r')
            given.rate = (uint32_t)value;
        else if (opt == 'b')
            given.bits = (uint32_t)value, shape = 1;
        else if (opt == 'c')
            given.channels = (uint32_t)value, shape = 1;
        else
            return usage();
    }
    // a WAV file says how its samples are made, so these would be passed over
    if (shape && !given.rate) {
        fprintf(stderr, "play: -b and -c are for files that are only samples, which -r is needed for\n");
        return usage();
    }
    audio = open("/dev/audio", O_WRONLY);
    if (audio < 0) {
        perror("play: /dev/audio");
        return 1;
    }
    if (optind == argc)
        status = play("-", &given);
    for (int i = optind; i < argc; i++)
        status |= play(argv[i], &given);
    close(audio);
    return status;
}
