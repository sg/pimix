// rx: receives a file that a terminal program sends with the XMODEM protocol, over the
// terminal that rx is run from.
//
//   rx [-t] FILE
//
// XMODEM sends a file in blocks of 128 or 1024 bytes and does not say how long the file is,
// so the last block arrives filled up with the character 0x1a. Those are kept, since in a
// file that is not text they cannot be told from its own last bytes; -t, for a text file,
// takes them off.
//
// Blocks are checked with a CRC if the sender knows how, and with a sum of their bytes if
// it does not.

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static void put(int c)
{
    unsigned char byte = (unsigned char)c;

    if (write(1, &byte, 1) != 1)
        return;
}

// Reads until the sender has been quiet for a second, so that what is left of something that
// could not be understood is not taken for the start of the next block.
static void purge(void)
{
    while (get(10) >= 0)
        ;
}

static int fill(unsigned char *buf, size_t n)
{
    for (size_t got = 0; got < n; got++) {
        int c = get(10);

        if (c < 0)
            return 0;
        buf[got] = (unsigned char)c;
    }
    return 1;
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

static int block_ok(const unsigned char *block, size_t size, int crc)
{
    const unsigned char *data = block + 2;
    unsigned sum = 0;

    if (block[0] != (unsigned char)~block[1])
        return 0;
    if (crc)
        return crc16(data, size) == ((unsigned)data[size] << 8 | data[size + 1]);
    for (size_t i = 0; i < size; i++)
        sum += data[i];
    return (sum & 0xff) == data[size];
}

static int write_all(int fd, const unsigned char *p, size_t n)
{
    while (n) {
        ssize_t wrote = write(fd, p, n);

        if (wrote < 0 && errno == EINTR)
            continue;
        if (wrote <= 0)
            return -1;
        p += wrote;
        n -= (size_t)wrote;
    }
    return 0;
}

int main(int argc, char *argv[])
{
    static unsigned char block[2 + 1024 + 2], held[1024];
    const char *failure = NULL, *name;
    size_t held_size = 0;
    long total = 0;
    int text = 0, crc = 1, started = 0, errors = 0, out, c;
    unsigned char expected = 1;

    while ((c = getopt(argc, argv, "t")) != -1) {
        if (c != 't') {
            fprintf(stderr, "usage: rx [-t] FILE\n");
            return 2;
        }
        text = 1;
    }
    if (argc - optind != 1) {
        fprintf(stderr, "usage: rx [-t] FILE\n");
        return 2;
    }
    name = argv[optind];
    if (tcgetattr(0, &saved) < 0) {
        fprintf(stderr, "rx: the file comes over the terminal rx is run from, and this is not one\n");
        return 1;
    }
    out = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) {
        fprintf(stderr, "rx: %s: %s\n", name, strerror(errno));
        return 1;
    }
    fprintf(stderr, "rx: ready for %s; start the XMODEM send now\n", name);

    signal(SIGTERM, stopped);
    signal(SIGHUP, stopped);
    raw = saved;
    cfmakeraw(&raw);
    tcsetattr(0, TCSAFLUSH, &raw);
    is_raw = 1;

    for (;;) {
        if (!started) {
            // about a minute of asking: first for blocks with a CRC, then for the older kind
            if (errors == 16) {
                failure = "nothing was sent";
                break;
            }
            crc = errors < 6;
            put(crc ? 'C' : NAK);
            c = get(crc ? 30 : 50);
        } else {
            c = get(100);
        }
        if (c == SOH || c == STX) {
            size_t size = c == SOH ? 128 : 1024;

            if (!fill(block, 2 + size + (crc ? 2 : 1)) || !block_ok(block, size, crc)) {
                purge();
            } else if (block[0] == expected) {
                // a block is written when the one after it has come, so that the last can
                // have its filling taken off
                if (write_all(out, held, held_size) < 0) {
                    failure = strerror(errno);
                    break;
                }
                total += (long)held_size;
                memcpy(held, block + 2, size);
                held_size = size;
                expected++;
                started = 1;
                errors = 0;
                put(ACK);
                continue;
            } else if (started && block[0] == (unsigned char)(expected - 1)) {
                // sent again because the answer to it was lost
                put(ACK);
                continue;
            } else {
                failure = "the blocks did not come in order";
                break;
            }
        } else if (c == EOT) {
            put(ACK);
            break;
        } else if (c == CAN) {
            if (get(10) == CAN) {
                failure = "the sender gave up";
                break;
            }
        } else if (c >= 0) {
            purge();
        }
        errors++;
        if (started) {
            if (errors > 10) {
                failure = "too many blocks came damaged or not at all";
                break;
            }
            put(NAK);
        }
    }

    if (!failure) {
        while (text && held_size && held[held_size - 1] == PAD)
            held_size--;
        if (write_all(out, held, held_size) < 0 || close(out) < 0)
            failure = strerror(errno);
        total += (long)held_size;
    }
    if (failure) {
        // tells the sender to stop, and waits until it has, or the shell would be given the
        // rest of the file as commands
        for (int i = 0; i < 8; i++)
            put(CAN);
        purge();
        unlink(name);
    }
    restore();
    // the terminal program takes a moment to show what it is sent again
    sleep(1);
    if (failure) {
        fprintf(stderr, "rx: %s: %s\n", name, failure);
        return 1;
    }
    fprintf(stderr, "rx: %s: %ld bytes\n", name, total);
    return 0;
}
