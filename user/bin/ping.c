// ping: sends echo requests to a host and times the answers.

#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

#include "netutil.h"

#define ECHO_REQUEST 8
#define ECHO_REPLY   0
#define HEADER       8

static volatile sig_atomic_t stopped;

static void stop(int sig)
{
    (void)sig;
    stopped = 1;
}

static uint16_t checksum(const uint8_t *data, size_t n)
{
    uint32_t sum = 0;

    for (size_t i = 0; i + 1 < n; i += 2)
        sum += (uint32_t)(data[i] << 8 | data[i + 1]);
    if (n & 1)
        sum += (uint32_t)data[n - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static int64_t now_us(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static int usage(void)
{
    fprintf(stderr, "usage: ping [-c COUNT] [-i SECONDS] [-s BYTES] [-W SECONDS] HOST\n");
    return 2;
}

int main(int argc, char **argv)
{
    static uint8_t packet[HEADER + 1472], answer[HEADER + 1472];
    struct sockaddr_in to;
    long count = 0, size = 56, interval_ms = 1000, wait_ms = 1000;
    int opt, fd;

    while ((opt = getopt(argc, argv, "c:i:s:W:")) != -1) {
        switch (opt) {
        case 'c':
            count = atol(optarg);
            break;
        case 'i':
            interval_ms = (long)(atof(optarg) * 1000);
            break;
        case 's':
            size = atol(optarg);
            break;
        case 'W':
            wait_ms = (long)(atof(optarg) * 1000);
            break;
        default:
            return usage();
        }
    }
    if (argc - optind != 1 || size < 0 || size > 1472 || count < 0)
        return usage();
    if (net_address("ping", argv[optind], NULL, SOCK_DGRAM, &to) < 0)
        return 2;
    fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    if (fd < 0) {
        perror("ping: socket");
        return 2;
    }
    signal(SIGINT, stop);

    uint16_t id = (uint16_t)getpid();
    long sent = 0, received = 0;
    int64_t least = 0, most = 0, total = 0;

    printf("PING %s (%s): %ld data bytes\n", argv[optind], inet_ntoa(to.sin_addr), size);
    for (uint16_t seq = 0; !stopped && (!count || sent < count); seq++) {
        int64_t start = now_us(), end = start + wait_ms * 1000;
        int answered = 0;

        memset(packet, 0, HEADER);
        packet[0] = ECHO_REQUEST;
        packet[4] = (uint8_t)(id >> 8);
        packet[5] = (uint8_t)id;
        packet[6] = (uint8_t)(seq >> 8);
        packet[7] = (uint8_t)seq;
        for (long i = 0; i < size; i++)
            packet[HEADER + i] = (uint8_t)i;

        uint16_t sum = checksum(packet, (size_t)(HEADER + size));

        packet[2] = (uint8_t)(sum >> 8);
        packet[3] = (uint8_t)sum;
        if (sendto(fd, packet, (size_t)(HEADER + size), 0, (struct sockaddr *)&to, sizeof to) < 0) {
            perror("ping: sendto");
            return 2;
        }
        sent++;

        while (!answered && !stopped) {
            struct pollfd p = { .fd = fd, .events = POLLIN };
            int64_t left = end - now_us();
            struct sockaddr_in from;
            socklen_t from_size = sizeof from;
            ssize_t n;

            if (left <= 0 || poll(&p, 1, (int)((left + 999) / 1000)) <= 0)
                break;
            n = recvfrom(fd, answer, sizeof answer, 0, (struct sockaddr *)&from, &from_size);
            // every ICMP message that arrives is seen here, other programs' answers included
            if (n < HEADER || answer[0] != ECHO_REPLY || (answer[4] << 8 | answer[5]) != id ||
                (answer[6] << 8 | answer[7]) != seq)
                continue;

            int64_t took = now_us() - start;

            printf("%zd bytes from %s: seq=%u time=%lld.%lld ms\n", n, inet_ntoa(from.sin_addr), (unsigned)seq,
                   (long long)(took / 1000), (long long)(took % 1000 / 100));
            least = !received || took < least ? took : least;
            most = took > most ? took : most;
            total += took;
            received++;
            answered = 1;
        }
        if (!answered && !stopped)
            printf("no answer to seq=%u\n", (unsigned)seq);
        if (!stopped && (!count || sent < count)) {
            int64_t rest = start + interval_ms * 1000 - now_us();

            if (rest > 0)
                usleep((useconds_t)rest);
        }
    }
    // the interrupt key's ^C is on the line the summary would otherwise start on
    printf("%s--- %s: %ld sent, %ld received", stopped ? "\n" : "", argv[optind], sent, received);
    if (received)
        printf(", times %lld.%lld/%lld.%lld/%lld.%lld ms least/mean/most", (long long)(least / 1000),
               (long long)(least % 1000 / 100), (long long)(total / received / 1000),
               (long long)(total / received % 1000 / 100), (long long)(most / 1000), (long long)(most % 1000 / 100));
    printf(" ---\n");
    return received ? 0 : 1;
}
