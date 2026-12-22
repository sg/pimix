// nc: joins the terminal, or whatever its input and output are, to a network connection.

#include <poll.h>
#include <stdlib.h>

#include "netutil.h"

static int usage(void)
{
    fprintf(stderr, "usage: nc [-u] HOST PORT     connects\n"
                    "       nc -l [-u] [-p] PORT  waits for one connection\n");
    return 2;
}

int main(int argc, char **argv)
{
    static char buf[2048];
    struct sockaddr_in address;
    int waits = 0, datagrams = 0, opt, fd, input_open = 1, count;
    const char *port = NULL, *host;
    // with datagrams and -l, answers go to whoever sent the first one
    int peer_known = 1;

    while ((opt = getopt(argc, argv, "lup:")) != -1) {
        switch (opt) {
        case 'l':
            waits = 1;
            break;
        case 'u':
            datagrams = 1;
            break;
        case 'p':
            // the port may also be given this way, as older versions of nc want it
            port = optarg;
            break;
        default:
            return usage();
        }
    }
    count = argc - optind;
    // other versions of nc take -p without -l as the port to connect from, which this one cannot choose
    if ((port && !waits) || count + (port != NULL) != (waits ? 1 : 2))
        return usage();
    host = waits ? NULL : argv[optind];
    if (!port)
        port = argv[argc - 1];

    if (datagrams) {
        if (net_address("nc", host, port, SOCK_DGRAM, &address) < 0)
            return 1;
        fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0 || (waits ? bind : connect)(fd, (struct sockaddr *)&address, sizeof address) < 0) {
            perror("nc");
            return 1;
        }
        peer_known = !waits;
    } else if (waits) {
        int listener = net_listen("nc", port);

        if (listener < 0)
            return 1;
        fd = accept(listener, NULL, NULL);
        if (fd < 0) {
            perror("nc: accept");
            return 1;
        }
        close(listener);
    } else {
        fd = net_connect("nc", host, port);
        if (fd < 0)
            return 1;
    }

    for (;;) {
        struct pollfd p[2] = { { .fd = fd, .events = POLLIN }, { .fd = input_open && peer_known ? 0 : -1, .events = POLLIN } };
        ssize_t n;

        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            perror("nc: poll");
            return 1;
        }
        if (p[0].revents) {
            socklen_t size = sizeof address;

            n = peer_known ? read(fd, buf, sizeof buf) : recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&address, &size);
            if (n < 0 && errno != EINTR) {
                perror("nc");
                return 1;
            }
            if (n == 0 && !datagrams)
                return 0;
            if (n > 0 && !peer_known) {
                connect(fd, (struct sockaddr *)&address, sizeof address);
                peer_known = 1;
            }
            if (n > 0 && write_all(1, buf, (size_t)n) < 0) {
                perror("nc");
                return 1;
            }
        }
        if (p[1].revents) {
            n = read(0, buf, sizeof buf);
            if (n > 0 && write_all(fd, buf, (size_t)n) < 0) {
                perror("nc");
                return 1;
            }
            if (n == 0) {
                // the other end is told that nothing more is coming, and may still answer
                input_open = 0;
                if (datagrams)
                    return 0;
                shutdown(fd, SHUT_WR);
            }
        }
    }
}
