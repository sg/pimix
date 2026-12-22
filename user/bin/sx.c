// sx: sends a file with the XMODEM protocol to a terminal program, over the terminal that sx
// is run from.
//
//   sx [-k] FILE     -k sends blocks of 1024 bytes while the file has that much left, in
//                    place of 128, which not every receiver takes
//
// XMODEM does not say how long the file is: its last block is filled up with the character
// 0x1a, which the receiver may or may not take off.

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define SOH 0x01
#define STX 0x02
#define EOT 0x04
#define ACK 0x06
#define NAK 0x15
#define CAN 0x18
#define PAD 0x1a

static struct termios saved, raw;
static int is_raw, wait_tenths = -1;

static void restore(void)
{
    if (is_raw)
        tcsetattr(0, TCSADRAIN, &saved);
    is_raw = 0;
}

static void stopped(int sig)
{
    restore();
    _exit(128 + sig);
}

// One byte from the terminal, or -1 if none comes within the time given.
static int get(int tenths)
{
    unsigned char c;

    if (tenths != wait_tenths) {
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = (cc_t)tenths;
        tcsetattr(0, TCSANOW, &raw);
        wait_tenths = tenths;
    }
    return read(0, &c, 1) == 1 ? c : -1;
}

static void put(const unsigned char *p, size_t n)
{
    while (n) {
        ssize_t wrote = write(1, p, n);

        if (wrote <= 0)
            return;
        p += wrote;
        n -= (size_t)wrote;
    }
}

static unsigned crc16(const unsigned char *p, size_t n)
{
    unsigned crc = 0;

    while (n--) {
        crc ^= (unsigned)*p++ << 8;
        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
    }
    return crc & 0xffff;
}

// Sends one block, filled up to its size, until the receiver has it; returns NULL or what
// went wrong.
static const char *send_block(const unsigned char *data, size_t n, size_t size, unsigned char number, int crc)
{
    static unsigned char packet[3 + 1024 + 2];
    size_t length = 3 + size;

    memcpy(packet + 3, data, n);
    memset(packet + 3 + n, PAD, size - n);
    packet[0] = size == 128 ? SOH : STX;
    packet[1] = number;
    packet[2] = (unsigned char)~number;
    if (crc) {
        unsigned check = crc16(packet + 3, size);

        packet[length++] = (unsigned char)(check >> 8);
        packet[length++] = (unsigned char)check;
    } else {
        unsigned sum = 0;

        for (size_t i = 0; i < size; i++)
            sum += packet[3 + i];
        packet[length++] = (unsigned char)sum;
    }
    for (int tries = 0; tries < 10; tries++) {
        int c;

        put(packet, length);
        c = get(100);
        if (c == ACK)
            return NULL;
        if (c == CAN && get(10) == CAN)
            return "the receiver gave up";
    }
    return "the receiver did not take a block";
}

// Reads a whole block's worth unless the file ends first; -1 for an error.
static long read_block(int fd, unsigned char *p, size_t n)
{
    size_t got = 0;

    while (got < n) {
        ssize_t part = read(fd, p + got, n - got);

        if (part < 0 && errno == EINTR)
            continue;
        if (part < 0)
            return -1;
        if (part == 0)
            break;
        got += (size_t)part;
    }
    return (long)got;
}

int main(int argc, char *argv[])
{
    static unsigned char data[1024];
    const unsigned char end = EOT, cancel[8] = { CAN, CAN, CAN, CAN, CAN, CAN, CAN, CAN };
    const char *failure = NULL, *name;
    struct stat st;
    size_t size = 128, piece;
    long total = 0, got;
    int crc = -1, in, c;
    unsigned char number = 1;

    while ((c = getopt(argc, argv, "k")) != -1) {
        if (c != 'k') {
            fprintf(stderr, "usage: sx [-k] FILE\n");
            return 2;
        }
        size = 1024;
    }
    if (argc - optind != 1) {
        fprintf(stderr, "usage: sx [-k] FILE\n");
        return 2;
    }
    name = argv[optind];
    if (tcgetattr(0, &saved) < 0) {
        fprintf(stderr, "sx: the file goes over the terminal sx is run from, and this is not one\n");
        return 1;
    }
    in = open(name, O_RDONLY);
    if (in < 0 || fstat(in, &st) < 0) {
        fprintf(stderr, "sx: %s: %s\n", name, strerror(errno));
        return 1;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "sx: %s: not a regular file, which is all sx can send\n", name);
        return 1;
    }
    fprintf(stderr, "sx: ready with %s, %ld bytes; start the XMODEM receive now\n", name, (long)st.st_size);

    signal(SIGTERM, stopped);
    signal(SIGHUP, stopped);
    raw = saved;
    cfmakeraw(&raw);
    tcsetattr(0, TCSAFLUSH, &raw);
    is_raw = 1;

    // the receiver says which kind of check it wants by what it asks with
    for (int waited = 0; crc < 0 && !failure;) {
        c = get(100);
        if (c == 'C')
            crc = 1;
        else if (c == NAK)
            crc = 0;
        else if (c == CAN && get(10) == CAN)
            failure = "the receiver gave up";
        else if (c < 0 && ++waited == 6)
            failure = "nothing asked for it";
    }
    // it may have asked more than once before it was heard
    tcflush(0, TCIFLUSH);

    while (!failure && (got = read_block(in, data, size)) != 0) {
        if (got < 0) {
            failure = strerror(errno);
            break;
        }
        // what is left over at the end of the file goes in small blocks, to be filled up less
        for (long at = 0; at < got && !failure; at += (long)piece) {
            size_t length;

            piece = got == (long)size ? size : 128;
            length = (size_t)(got - at) < piece ? (size_t)(got - at) : piece;
            failure = send_block(data + at, length, piece, number++, crc);
        }
        total += got;
    }
    for (int tries = 0; !failure; tries++) {
        if (tries == 10) {
            failure = "the receiver did not answer at the end";
            break;
        }
        put(&end, 1);
        if (get(100) == ACK)
            break;
    }
    if (failure) {
        put(cancel, sizeof cancel);
        while (get(10) >= 0)
            ;
    }
    restore();
    // the terminal program takes a moment to show what it is sent again
    sleep(1);
    if (failure) {
        fprintf(stderr, "sx: %s: %s\n", name, failure);
        return 1;
    }
    fprintf(stderr, "sx: %s: %ld bytes\n", name, total);
    return 0;
}
