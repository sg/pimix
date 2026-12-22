// i2c: talks to the devices on the I2C bus of the PicoCalc's header, pin 4 (SDA) and pin 5
// (SCL).
//
//   i2c [-s SPEED] scan                     the addresses at which a device answers
//   i2c [-s SPEED] read ADDRESS COUNT       reads bytes from a device
//   i2c [-s SPEED] write ADDRESS BYTE ...   writes bytes to a device
//   i2c [-s SPEED] get ADDRESS REGISTER [COUNT]
//                                           writes the register's number, then reads from it
//
// Numbers are decimal, or hexadecimal with 0x in front. The speed is in bits a second,
// 100000 unless given.

#include <errno.h>
#include <fcntl.h>
#include <pimix/abi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int bus;

static int usage(void)
{
    fprintf(stderr, "usage: i2c [-s SPEED] scan\n"
                    "       i2c [-s SPEED] read ADDRESS COUNT\n"
                    "       i2c [-s SPEED] write ADDRESS BYTE ...\n"
                    "       i2c [-s SPEED] get ADDRESS REGISTER [COUNT]\n");
    return 2;
}

static long number(const char *text, long least, long most)
{
    char *end;
    // hexadecimal after 0x, and decimal otherwise, so that 08 is eight rather than bad octal
    int hex = text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    long value = strtol(text + (hex ? 2 : 0), &end, hex ? 16 : 10);

    if (end == text + (hex ? 2 : 0) || *end || value < least || value > most) {
        fprintf(stderr, "i2c: %s: not a number from %ld to %ld\n", text, least, most);
        exit(2);
    }
    return value;
}

static int transfer(unsigned address, const uint8_t *out, size_t out_bytes, uint8_t *in, size_t in_bytes)
{
    struct pimix_i2c_transfer t = {
        .address = (uint16_t)address,
        .write = out,
        .write_bytes = (uint32_t)out_bytes,
        .read = in,
        .read_bytes = (uint32_t)in_bytes,
    };

    return ioctl(bus, PIMIX_I2C_TRANSFER, &t);
}

static int failed(unsigned address)
{
    if (errno == ENXIO)
        fprintf(stderr, "i2c: no device answers at 0x%02x\n", address);
    else
        fprintf(stderr, "i2c: 0x%02x: %s\n", address, strerror(errno));
    return 1;
}

static void print(const uint8_t *bytes, size_t n)
{
    for (size_t i = 0; i < n; i++)
        printf("%02x%c", bytes[i], i % 16 == 15 || i == n - 1 ? '\n' : ' ');
}

static int scan(void)
{
    int found = 0;

    for (unsigned address = 8; address <= 0x77; address++) {
        uint8_t byte;

        if (transfer(address, NULL, 0, &byte, 1) == 0) {
            printf("0x%02x\n", address);
            found = 1;
        } else if (errno != ENXIO) {
            return failed(address);
        }
    }
    if (!found)
        fprintf(stderr, "i2c: no device answers at any address\n");
    return !found;
}

int main(int argc, char **argv)
{
    static uint8_t in[256], out[64];
    long speed = 0;
    int opt;

    while ((opt = getopt(argc, argv, "s:")) != -1) {
        if (opt != 's')
            return usage();
        speed = number(optarg, 10000, 1000000);
    }
    argc -= optind;
    argv += optind;
    if (argc < 1)
        return usage();

    bus = open("/dev/i2c0", O_RDWR);
    if (bus < 0) {
        if (errno == EBUSY)
            fprintf(stderr, "i2c: pins 4 and 5 are in use: see /proc/pins\n");
        else
            perror("i2c: /dev/i2c0");
        return 1;
    }
    if (speed) {
        uint32_t hz = (uint32_t)speed;

        if (ioctl(bus, PIMIX_I2C_SPEED, &hz) < 0) {
            perror("i2c: speed");
            return 1;
        }
    }

    if (!strcmp(argv[0], "scan") && argc == 1)
        return scan();
    if (argc < 3)
        return usage();

    unsigned address = (unsigned)number(argv[1], 8, 0x77);

    if (!strcmp(argv[0], "read") && argc == 3) {
        size_t count = (size_t)number(argv[2], 1, sizeof in);

        if (transfer(address, NULL, 0, in, count) < 0)
            return failed(address);
        print(in, count);
        return 0;
    }
    if (!strcmp(argv[0], "write") && argc - 2 <= (int)sizeof out) {
        for (int i = 2; i < argc; i++)
            out[i - 2] = (uint8_t)number(argv[i], 0, 255);
        return transfer(address, out, (size_t)(argc - 2), NULL, 0) < 0 ? failed(address) : 0;
    }
    if (!strcmp(argv[0], "get") && argc <= 4) {
        size_t count = argc == 4 ? (size_t)number(argv[3], 1, sizeof in) : 1;

        out[0] = (uint8_t)number(argv[2], 0, 255);
        if (transfer(address, out, 1, in, count) < 0)
            return failed(address);
        print(in, count);
        return 0;
    }
    return usage();
}
