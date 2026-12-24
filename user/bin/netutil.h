// What the network programs share.

#ifndef PIMIX_BIN_NETUTIL_H
#define PIMIX_BIN_NETUTIL_H

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// Looks up a host and a port or service; on failure says why, as `program`, and returns -1.
static inline int net_address(const char *program, const char *host, const char *port, int type,
                              struct sockaddr_in *address)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = type, .ai_flags = host ? 0 : AI_PASSIVE };
    struct addrinfo *found;
    int err = getaddrinfo(host, port, &hints, &found);

    if (err) {
        fprintf(stderr, "%s: %s: %s\n", program, host ? host : port, gai_strerror(err));
        return -1;
    }
    memcpy(address, found->ai_addr, sizeof *address);
    freeaddrinfo(found);
    return 0;
}

// A stream connected to host:port, or -1 after saying why.
static inline int net_connect(const char *program, const char *host, const char *port)
{
    struct sockaddr_in address;
    int fd;

    if (net_address(program, host, port, SOCK_STREAM, &address) < 0)
        return -1;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof address) < 0) {
        fprintf(stderr, "%s: %s port %s: %s\n", program, host, port, strerror(errno));
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

// A stream that waits for connections to a port on every address, or -1 after saying why.
static inline int net_listen(const char *program, const char *port)
{
    struct sockaddr_in address;
    int fd, on = 1;

    if (net_address(program, NULL, port, SOCK_STREAM, &address) < 0)
        return -1;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0)
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    if (fd < 0 || bind(fd, (struct sockaddr *)&address, sizeof address) < 0 || listen(fd, 4) < 0) {
        fprintf(stderr, "%s: port %s: %s\n", program, port, strerror(errno));
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

// Writes all n bytes, however many writes that takes; 0, or -1 with errno set.
static inline int write_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;

    while (n) {
        ssize_t done = write(fd, p, n);

        if (done < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += done;
        n -= (size_t)done;
    }
    return 0;
}

// Who a connection is from, for the log.
static inline const char *net_peer(int sock)
{
    struct sockaddr_in from;
    socklen_t size = sizeof from;

    return getpeername(sock, (struct sockaddr *)&from, &size) < 0 ? "an unknown address" : inet_ntoa(from.sin_addr);
}

#endif
