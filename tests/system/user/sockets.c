// The socket calls, poll() and select(), tried over the address every machine has for itself,
// so that no network need be joined. One process plays both ends of each connection, which is
// why nearly every socket here is told not to wait.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            printf("sockets: line %d: %s (errno %d)\n", __LINE__, #cond, errno);     \
            failures++;                                                               \
        }                                                                             \
    } while (0)

static struct sockaddr_in local(int port)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };

    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

static long long now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int ready(int fd, short events, int timeout_ms)
{
    struct pollfd p = { .fd = fd, .events = events };

    return poll(&p, 1, timeout_ms) == 1 ? p.revents : 0;
}

static void datagrams(void)
{
    int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in at = local(5001), from = { 0 }, mine = { 0 };
    socklen_t size = sizeof from;
    struct timeval tenth = { .tv_usec = 100000 };
    char buf[32];
    long long start;

    CHECK(a >= 0 && b >= 0);
    CHECK(bind(a, (struct sockaddr *)&at, sizeof at) == 0);
    CHECK(recv(a, buf, sizeof buf, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(ready(a, POLLIN, 0) == 0);
    CHECK(sendto(b, "first", 5, 0, (struct sockaddr *)&at, sizeof at) == 5);
    CHECK(ready(a, POLLIN, 2000) & POLLIN);
    CHECK(recvfrom(a, buf, sizeof buf, 0, (struct sockaddr *)&from, &size) == 5 && !memcmp(buf, "first", 5));
    size = sizeof mine;
    CHECK(getsockname(b, (struct sockaddr *)&mine, &size) == 0 && size == sizeof mine);
    CHECK(from.sin_family == AF_INET && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && from.sin_port == mine.sin_port);

    // connected, a datagram socket sends without being told where
    CHECK(send(b, "x", 1, 0) == -1 && errno == EDESTADDRREQ);
    CHECK(connect(b, (struct sockaddr *)&at, sizeof at) == 0);
    CHECK(write(b, "second", 6) == 6);
    CHECK(ready(a, POLLIN, 2000) & POLLIN);
    // a datagram is cut to the room there is for it
    CHECK(read(a, buf, 3) == 3 && !memcmp(buf, "sec", 3));
    CHECK(ready(a, POLLIN, 0) == 0);

    CHECK(setsockopt(a, SOL_SOCKET, SO_RCVTIMEO, &tenth, sizeof tenth) == 0);
    start = now_ms();
    CHECK(recv(a, buf, sizeof buf, 0) == -1 && errno == EAGAIN);
    CHECK(now_ms() - start >= 90 && now_ms() - start < 1000);
    CHECK(listen(a, 1) == -1 && errno == EOPNOTSUPP);
    close(a);
    close(b);
}

static void streams(void)
{
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int second = socket(AF_INET, SOCK_STREAM, 0), on = 1, error = -1, kind = 0, server, result;
    struct sockaddr_in at = local(5002), peer = { 0 };
    socklen_t size = sizeof peer;
    struct timeval none = { 0 };
    struct stat st;
    fd_set reads;
    char buf[32];

    CHECK(listener >= 0 && client >= 0 && second >= 0);
    CHECK(setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) == 0);
    CHECK(bind(listener, (struct sockaddr *)&at, sizeof at) == 0);
    CHECK(listen(listener, 2) == 0);
    CHECK(bind(second, (struct sockaddr *)&at, sizeof at) == -1 && errno == EADDRINUSE);
    close(second);
    CHECK(accept(listener, NULL, NULL) == -1 && errno == EAGAIN);
    CHECK(fstat(listener, &st) == 0 && S_ISSOCK(st.st_mode));
    size = sizeof kind;
    CHECK(getsockopt(listener, SOL_SOCKET, SO_TYPE, &kind, &size) == 0 && kind == SOCK_STREAM);

    result = connect(client, (struct sockaddr *)&at, sizeof at);
    CHECK(result == 0 || errno == EINPROGRESS);
    CHECK(ready(listener, POLLIN, 2000) & POLLIN);
    size = sizeof peer;
    server = accept4(listener, (struct sockaddr *)&peer, &size, SOCK_NONBLOCK);
    CHECK(server >= 0 && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    CHECK(ready(client, POLLOUT, 2000) & POLLOUT);
    size = sizeof error;
    CHECK(getsockopt(client, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0);
    size = sizeof peer;
    CHECK(getpeername(client, (struct sockaddr *)&peer, &size) == 0 && peer.sin_port == htons(5002));
    CHECK(getsockname(server, (struct sockaddr *)&peer, &size) == 0 && peer.sin_port == htons(5002));
    CHECK(setsockopt(client, IPPROTO_TCP, 1, &on, sizeof on) == 0);

    CHECK(read(server, buf, sizeof buf) == -1 && errno == EAGAIN);
    FD_ZERO(&reads);
    FD_SET(server, &reads);
    CHECK(select(server + 1, &reads, NULL, NULL, &none) == 0 && !FD_ISSET(server, &reads));
    CHECK(send(client, "hello", 5, 0) == 5);
    FD_ZERO(&reads);
    FD_SET(server, &reads);
    CHECK(select(server + 1, &reads, NULL, NULL, NULL) == 1 && FD_ISSET(server, &reads));
    CHECK(recv(server, buf, sizeof buf, MSG_PEEK) == 5 && !memcmp(buf, "hello", 5));
    CHECK(recv(server, buf, 2, 0) == 2 && !memcmp(buf, "he", 2));
    CHECK(read(server, buf, sizeof buf) == 3 && !memcmp(buf, "llo", 3));

    // one end says it has no more to send, and can still be sent to
    CHECK(shutdown(client, SHUT_WR) == 0);
    CHECK(ready(server, POLLIN, 2000) & POLLIN);
    CHECK(read(server, buf, sizeof buf) == 0);
    CHECK(write(server, "bye", 3) == 3);
    CHECK(ready(client, POLLIN, 2000) & POLLIN);
    CHECK(read(client, buf, sizeof buf) == 3 && !memcmp(buf, "bye", 3));
    close(server);
    CHECK(ready(client, POLLIN, 2000) & POLLIN);
    CHECK(read(client, buf, sizeof buf) == 0);
    close(client);
    close(listener);
}

// More than the two ends hold between them, so that each has to wait for the other.
static void a_long_stream(void)
{
    static uint8_t out[3000], in[3000];
    int listener = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), server = -1;
    struct sockaddr_in at = local(5003);
    size_t sent = 0, received = 0, total = 200000;
    uint32_t sum_out = 0, sum_in = 0;
    int full = 0, result;
    long long end = now_ms() + 60000;

    CHECK(bind(listener, (struct sockaddr *)&at, sizeof at) == 0 && listen(listener, 1) == 0);
    result = connect(client, (struct sockaddr *)&at, sizeof at);
    CHECK(result == 0 || errno == EINPROGRESS);
    server = accept(listener, NULL, NULL);
    CHECK(server >= 0);
    CHECK(fcntl(server, F_SETFL, O_RDWR | O_NONBLOCK) == 0);
    CHECK(ready(client, POLLOUT, 2000) & POLLOUT);
    while (received < total && now_ms() < end) {
        struct pollfd p[2] = { { .fd = client, .events = sent < total ? POLLOUT : 0 }, { .fd = server, .events = POLLIN } };
        ssize_t n;

        if (poll(p, 2, 5000) <= 0)
            break;
        // nothing is read until the writer has been made to wait once
        if (p[0].revents & POLLOUT) {
            size_t want = total - sent < sizeof out ? total - sent : sizeof out;

            for (size_t i = 0; i < want; i++)
                out[i] = (uint8_t)((sent + i) * 7 + ((sent + i) >> 8));
            n = write(client, out, want);
            if (n < 0 && errno == EAGAIN) {
                full = 1;
            } else if (n > 0) {
                for (ssize_t i = 0; i < n; i++)
                    sum_out = sum_out * 31 + out[i];
                sent += (size_t)n;
            }
        } else if (sent < total) {
            full = 1;
        }
        if ((p[1].revents & POLLIN) && (full || sent == total)) {
            n = read(server, in, sizeof in);
            for (ssize_t i = 0; i < n; i++)
                sum_in = sum_in * 31 + in[i];
            if (n > 0)
                received += (size_t)n;
        }
    }
    CHECK(full);
    CHECK(sent == total && received == total && sum_in == sum_out);
    close(client);
    close(server);
    close(listener);
}

static void refusals(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0), pipes[2];
    struct sockaddr_in nobody = local(5999);
    char c;

    CHECK(connect(fd, (struct sockaddr *)&nobody, sizeof nobody) == -1 && errno == ECONNREFUSED);
    close(fd);
    CHECK(socket(10, SOCK_STREAM, 0) == -1 && errno == EAFNOSUPPORT);
    CHECK(socket(AF_INET, 9, 0) == -1 && errno == EPROTONOSUPPORT);
    CHECK(recv(0, &c, 1, MSG_DONTWAIT) == -1 && errno == ENOTSOCK);
    CHECK(listen(99, 1) == -1 && errno == EBADF);

    CHECK(pipe(pipes) == 0);
    CHECK(ready(pipes[0], POLLIN, 0) == 0);
    CHECK(ready(pipes[1], POLLOUT, 0) & POLLOUT);
    CHECK(write(pipes[1], "x", 1) == 1);
    CHECK(ready(pipes[0], POLLIN, 0) & POLLIN);
    CHECK(read(pipes[0], &c, 1) == 1);
    close(pipes[1]);
    CHECK(ready(pipes[0], POLLIN, 0) & POLLHUP);
    close(pipes[0]);
    CHECK(ready(98, POLLIN, 0) & POLLNVAL);
}

static void waits(void)
{
    struct timeval twentieth = { .tv_usec = 50000 };
    long long start = now_ms();

    CHECK(select(0, NULL, NULL, NULL, &twentieth) == 0);
    CHECK(now_ms() - start >= 40 && now_ms() - start < 1000);
    start = now_ms();
    CHECK(poll(NULL, 0, 50) == 0);
    CHECK(now_ms() - start >= 40 && now_ms() - start < 1000);
}

static void names(void)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *found = NULL;
    struct in_addr a;
    struct hostent *host;
    char text[INET_ADDRSTRLEN];

    CHECK(inet_pton(AF_INET, "192.168.7.250", &a) == 1 && a.s_addr == htonl(0xc0a807fa));
    CHECK(inet_ntop(AF_INET, &a, text, sizeof text) && !strcmp(text, "192.168.7.250"));
    CHECK(inet_aton("1.2.3", &a) == 0 && inet_aton("1.2.3.256", &a) == 0 && inet_aton("1.2.3.4x", &a) == 0);
    CHECK(getaddrinfo("127.0.0.1", "http", &hints, &found) == 0 && found &&
          ((struct sockaddr_in *)found->ai_addr)->sin_port == htons(80) &&
          ((struct sockaddr_in *)found->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    freeaddrinfo(found);
    CHECK(getaddrinfo("127.0.0.1", "no-such-service", &hints, &found) == EAI_SERVICE);
    host = gethostbyname("localhost");
    CHECK(host && host->h_length == 4 && !memcmp(host->h_addr, "\x7f\0\0\1", 4));
}

// Waits for a key with poll(), as a program does that also has a socket to watch.
static int keys(void)
{
    int fd = open("/dev/kbd", O_RDONLY);
    uint8_t event[2];

    CHECK(fd >= 0);
    CHECK(ready(fd, POLLIN, 0) == 0);
    printf("waiting\n");
    CHECK(ready(fd, POLLIN, 20000) & POLLIN);
    CHECK(read(fd, event, sizeof event) == 2);
    printf("key %d %x\n", event[0], event[1]);
    close(fd);
    return failures != 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "keys"))
        return keys();
    signal(SIGPIPE, SIG_IGN);
    datagrams();
    streams();
    a_long_stream();
    refusals();
    waits();
    names();
    printf("sockets: %d failures\n", failures);
    return failures != 0;
}
