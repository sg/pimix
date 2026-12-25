// ntpdate: sets the clock from a time server.

#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <syslog.h>
#include <time.h>

#include "clockfile.h"
#include "netutil.h"

// Seconds from 1900, where the protocol's time starts, to 1970, where the system's does.
#define TO_1970 2208988800u

int main(int argc, char **argv)
{
    const char *server = "pool.ntp.org", *port = "123";
    struct sockaddr_in to;
    int query_only = 0, opt, fd;

    while ((opt = getopt(argc, argv, "qp:")) != -1) {
        if (opt == 'q') {
            query_only = 1;
        } else if (opt == 'p') {
            port = optarg;
        } else {
            fprintf(stderr, "usage: ntpdate [-q] [-p PORT] [SERVER]      -q prints the time and does not set it;\n"
                            "                                           pool.ntp.org and port 123 if not given\n");
            return 2;
        }
    }
    if (optind < argc)
        server = argv[optind];
    if (net_address("ntpdate", server, port, SOCK_DGRAM, &to) < 0)
        return 1;
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("ntpdate: socket");
        return 1;
    }

    for (int attempt = 0; attempt < 3; attempt++) {
        // version 4, as a client; the rest of a request may be all zeroes
        uint8_t packet[48] = { 4 << 3 | 3 };
        struct pollfd p = { .fd = fd, .events = POLLIN };
        struct timespec sent, now;
        ssize_t n;

        clock_gettime(CLOCK_MONOTONIC, &sent);
        if (sendto(fd, packet, sizeof packet, 0, (struct sockaddr *)&to, sizeof to) < 0) {
            perror("ntpdate: sendto");
            return 1;
        }
        if (poll(&p, 1, 2000) <= 0)
            continue;
        n = recv(fd, packet, sizeof packet, 0);
        // a server that does not know the time says so with a stratum of 0
        if (n < 48 || (packet[0] & 7) != 4 || packet[1] == 0)
            continue;
        clock_gettime(CLOCK_MONOTONIC, &now);

        uint32_t seconds = (uint32_t)packet[40] << 24 | (uint32_t)packet[41] << 16 | (uint32_t)packet[42] << 8 | packet[43];
        uint32_t fraction = (uint32_t)packet[44] << 24 | (uint32_t)packet[45] << 16 | (uint32_t)packet[46] << 8 | packet[47];
        // half of the time the question and answer took is how old the answer is by now
        int64_t way_ns = ((int64_t)(now.tv_sec - sent.tv_sec) * 1000000000 + (now.tv_nsec - sent.tv_nsec)) / 2;
        int64_t ns = (int64_t)(((uint64_t)fraction * 1000000000u) >> 32) + way_ns;
        // a count that has wrapped round is a time after 2036
        struct timespec t = { .tv_sec = (time_t)(seconds - TO_1970) + (seconds < TO_1970 ? ((time_t)1 << 32) : 0) + ns / 1000000000,
                              .tv_nsec = (long)(ns % 1000000000) };
        char text[40];

        if (!query_only) {
            struct timespec was;

            clock_gettime(CLOCK_REALTIME, &was);
            if (clock_settime(CLOCK_REALTIME, &t) < 0) {
                perror("ntpdate: setting the clock");
                return 1;
            }
            save_time();
            openlog("ntpdate", 0, LOG_DAEMON);
            syslog(LOG_NOTICE, "the clock is set from %s, by %+lld seconds", inet_ntoa(to.sin_addr),
                   (long long)(t.tv_sec - was.tv_sec));
        }
        strftime(text, sizeof text, "%Y-%m-%d %H:%M:%S", gmtime(&t.tv_sec));
        printf("%s UTC from %s%s\n", text, inet_ntoa(to.sin_addr), query_only ? "" : ", and the clock is set");
        return 0;
    }
    fprintf(stderr, "ntpdate: %s does not answer\n", server);
    return 1;
}
