#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>

#include "sys.h"

int socket(int domain, int type, int protocol)
{
    return (int)__result(__sys_socket(domain, type, protocol));
}

int bind(int fd, const struct sockaddr *address, socklen_t size)
{
    return (int)__result(__sys_bind(fd, address, size));
}

int connect(int fd, const struct sockaddr *address, socklen_t size)
{
    return (int)__result(__sys_connect(fd, address, size));
}

int listen(int fd, int backlog)
{
    return (int)__result(__sys_listen(fd, backlog));
}

int accept4(int fd, struct sockaddr *address, socklen_t *size, int flags)
{
    return (int)__result(__sys_accept(fd, address, size, flags));
}

int accept(int fd, struct sockaddr *address, socklen_t *size)
{
    return accept4(fd, address, size, 0);
}

ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *address, socklen_t size)
{
    return (ssize_t)__result(__sys_sendto(fd, buf, n, flags, address, size));
}

ssize_t send(int fd, const void *buf, size_t n, int flags)
{
    return sendto(fd, buf, n, flags, NULL, 0);
}

ssize_t recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *address, socklen_t *size)
{
    return (ssize_t)__result(__sys_recvfrom(fd, buf, n, flags, address, size));
}

ssize_t recv(int fd, void *buf, size_t n, int flags)
{
    return recvfrom(fd, buf, n, flags, NULL, NULL);
}

int shutdown(int fd, int how)
{
    return (int)__result(__sys_shutdown(fd, how));
}

int getsockname(int fd, struct sockaddr *address, socklen_t *size)
{
    return (int)__result(__sys_getsockname(fd, address, size));
}

int getpeername(int fd, struct sockaddr *address, socklen_t *size)
{
    return (int)__result(__sys_getpeername(fd, address, size));
}

int setsockopt(int fd, int level, int option, const void *value, socklen_t size)
{
    return (int)__result(__sys_setsockopt(fd, level, option, value, size));
}

int getsockopt(int fd, int level, int option, void *value, socklen_t *size)
{
    return (int)__result(__sys_getsockopt(fd, level, option, value, size));
}

int poll(struct pollfd fds[], nfds_t count, int timeout_ms)
{
    _Static_assert(sizeof(struct pollfd) == sizeof(struct pimix_pollfd), "pollfd is not the kernel's");
    return (int)__result(__sys_poll((struct pimix_pollfd *)fds, (unsigned)count, timeout_ms));
}

int select(int count, fd_set *reads, fd_set *writes, fd_set *excepts, struct timeval *timeout)
{
    struct pollfd fds[PIMIX_OPEN_MAX];
    int used = 0, ready = 0;

    if (count < 0 || count > PIMIX_OPEN_MAX) {
        errno = EINVAL;
        return -1;
    }
    for (int fd = 0; fd < count; fd++) {
        short events = (short)((reads && FD_ISSET(fd, reads) ? POLLIN : 0) |
                               (writes && FD_ISSET(fd, writes) ? POLLOUT : 0) |
                               (excepts && FD_ISSET(fd, excepts) ? POLLPRI : 0));

        if (events)
            fds[used++] = (struct pollfd){ .fd = fd, .events = events };
    }

    int ms = timeout ? (int)(timeout->tv_sec * 1000 + (timeout->tv_usec + 999) / 1000) : -1;

    if (poll(fds, (nfds_t)used, ms) < 0)
        return -1;
    for (int i = 0; i < used; i++) {
        int fd = fds[i].fd;
        short now = fds[i].revents;

        if (now & POLLNVAL) {
            errno = EBADF;
            return -1;
        }
        // an end of file or an error is something a read or a write will not wait for
        if (reads && FD_ISSET(fd, reads)) {
            if (now & (POLLIN | POLLHUP | POLLERR))
                ready++;
            else
                FD_CLR(fd, reads);
        }
        if (writes && FD_ISSET(fd, writes)) {
            if (now & (POLLOUT | POLLERR))
                ready++;
            else
                FD_CLR(fd, writes);
        }
        if (excepts && FD_ISSET(fd, excepts)) {
            if (now & POLLPRI)
                ready++;
            else
                FD_CLR(fd, excepts);
        }
    }
    return ready;
}

int inet_aton(const char *text, struct in_addr *address)
{
    uint32_t value = 0;

    for (int part = 0; part < 4; part++) {
        char *end;
        unsigned long n = strtoul(text, &end, 10);

        if (end == text || n > 255 || *end != (part < 3 ? '.' : '\0'))
            return 0;
        value = value << 8 | (uint32_t)n;
        text = end + 1;
    }
    if (address)
        address->s_addr = htonl(value);
    return 1;
}

in_addr_t inet_addr(const char *text)
{
    struct in_addr a;

    return inet_aton(text, &a) ? a.s_addr : INADDR_NONE;
}

const char *inet_ntop(int family, const void *address, char *text, socklen_t size)
{
    const unsigned char *b = address;

    if (family != AF_INET) {
        errno = EAFNOSUPPORT;
        return NULL;
    }
    if ((socklen_t)snprintf(text, size, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]) >= size) {
        errno = ENOSPC;
        return NULL;
    }
    return text;
}

char *inet_ntoa(struct in_addr address)
{
    static char text[INET_ADDRSTRLEN];

    inet_ntop(AF_INET, &address, text, sizeof text);
    return text;
}

int inet_pton(int family, const char *text, void *address)
{
    if (family != AF_INET) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    return inet_aton(text, address);
}

// 0 and the address, or the error as getaddrinfo() gives it.
static int lookup(const char *name, struct in_addr *address)
{
    uint32_t found;
    long err;

    if (inet_aton(name, address))
        return 0;
    err = __sys_resolve(name, &found);
    if (err == -ENOENT)
        return EAI_NONAME;
    if (err == -EAGAIN || err == -ETIMEDOUT || err == -EHOSTUNREACH)
        return EAI_AGAIN;
    if (err < 0) {
        errno = (int)-err;
        return EAI_SYSTEM;
    }
    address->s_addr = found;
    return 0;
}

struct hostent *gethostbyname(const char *name)
{
    static struct in_addr address;
    static char *addresses[] = { (char *)&address, NULL };
    static char *aliases[] = { NULL };
    static char kept[256];
    static struct hostent host = {
        .h_name = kept,
        .h_aliases = aliases,
        .h_addrtype = AF_INET,
        .h_length = sizeof address,
        .h_addr_list = addresses,
    };

    if (lookup(name, &address))
        return NULL;
    snprintf(kept, sizeof kept, "%s", name);
    return &host;
}

static const struct {
    const char *name;
    int port;
} services[] = {
    { "ftp", 21 }, { "ssh", 22 }, { "telnet", 23 }, { "smtp", 25 }, { "domain", 53 },
    { "http", 80 }, { "ntp", 123 }, { "https", 443 },
};

int getaddrinfo(const char *host, const char *service, const struct addrinfo *hints, struct addrinfo **result)
{
    struct in_addr address = { htonl(hints && (hints->ai_flags & AI_PASSIVE) ? INADDR_ANY : INADDR_LOOPBACK) };
    long port = 0;
    int err;

    if (hints && hints->ai_family != AF_UNSPEC && hints->ai_family != AF_INET)
        return EAI_FAMILY;
    if (!host && !service)
        return EAI_NONAME;
    if (service) {
        char *end;

        port = strtol(service, &end, 10);
        if (*end || end == service) {
            port = -1;
            for (size_t i = 0; i < sizeof services / sizeof services[0]; i++) {
                if (!strcmp(service, services[i].name))
                    port = services[i].port;
            }
        }
        if (port < 0 || port > 65535)
            return EAI_SERVICE;
    }
    if (host) {
        if (hints && (hints->ai_flags & AI_NUMERICHOST))
            err = inet_aton(host, &address) ? 0 : EAI_NONAME;
        else
            err = lookup(host, &address);
        if (err)
            return err;
    }

    // one piece of memory for both, so that freeing the first frees all
    struct {
        struct addrinfo info;
        struct sockaddr_in address;
    } *made = calloc(1, sizeof *made);

    if (!made)
        return EAI_MEMORY;
    made->address.sin_family = AF_INET;
    made->address.sin_port = htons((uint16_t)port);
    made->address.sin_addr = address;
    made->info.ai_family = AF_INET;
    made->info.ai_socktype = hints && hints->ai_socktype ? hints->ai_socktype : SOCK_STREAM;
    made->info.ai_protocol = hints ? hints->ai_protocol : 0;
    made->info.ai_addrlen = sizeof made->address;
    made->info.ai_addr = (struct sockaddr *)&made->address;
    *result = &made->info;
    return 0;
}

void freeaddrinfo(struct addrinfo *result)
{
    free(result);
}

const char *gai_strerror(int error)
{
    switch (error) {
    case EAI_NONAME:
        return "No such host";
    case EAI_AGAIN:
        return "No answer from the name server";
    case EAI_SERVICE:
        return "No such service";
    case EAI_FAMILY:
        return "Only IPv4 addresses are known here";
    case EAI_MEMORY:
        return "Out of memory";
    case EAI_SYSTEM:
        return strerror(errno);
    default:
        return "The name could not be looked up";
    }
}
