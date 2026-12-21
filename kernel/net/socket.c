#include "net/socket.h"
#include <errno.h>
#include <string.h>
#include "core/cred.h"
#include "core/arch.h"
#include "core/kmem.h"
#include "core/sched.h"
#include "fs/poll.h"
#include "fs/procfs.h"
#include "fs/vfs.h"
#include "lwip/api.h"
#include "lwip/ip.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"
#include "net/net.h"
#include "pimix/abi.h"

// A socket is one of lwIP's connections, always used without waiting inside lwIP: when lwIP
// has nothing to give or no room to take, the task sleeps here, where a signal can wake it and
// poll() can see what it waits for. Any call into lwIP may sleep for the lock, and another
// task may use the same socket meanwhile.
struct sock {
    struct netconn *conn;
    struct waitq wait;
    // bytes of a stream that lwIP has handed over and no program has read, and how many of
    // the first buffer have been read
    struct pbuf *held;
    uint16_t held_at;
    // kept by lwIP's callback: how many things wait to be received or accepted, whether
    // there is room to send, and whether the connection has failed
    int16_t incoming;
    uint8_t room;
    uint8_t failed;
    // PIMIX_SOCK_STREAM and the rest
    uint8_t type;
    // datagrams are ICMP messages, which programs get without the IP header in front
    uint8_t icmp;
    uint8_t connecting;
    // a datagram socket that has been told where its datagrams go
    uint8_t aimed;
    // the other end has sent all it is going to
    uint8_t ended;
    // the error the connection failed with, for SO_ERROR
    int32_t error;
    uint32_t receive_ticks;
    uint32_t send_ticks;
    // the user whose program made it, for /proc/net
    uint32_t uid;
    struct list link;
};

static const struct file_ops socket_ops;
// every socket a program has a descriptor for, changed and read with the network's lock held
static struct list socks = { &socks, &socks };

// Called by lwIP, which holds the lock, whenever something about a connection changes.
static void changed(struct netconn *conn, enum netconn_evt what, u16_t len)
{
    (void)len;
    uint32_t state = irq_save();

    // a connection that accept() has not been called for yet has a count here, which starts
    // at -1 and goes down for everything that arrives; no address in the kernel is negative
    if (conn->callback_arg.socket < 0) {
        if (what == NETCONN_EVT_RCVPLUS)
            conn->callback_arg.socket--;
        irq_restore(state);
        return;
    }

    struct sock *s = conn->callback_arg.ptr;

    if (s) {
        switch (what) {
        case NETCONN_EVT_RCVPLUS:
            s->incoming++;
            break;
        case NETCONN_EVT_RCVMINUS:
            s->incoming--;
            break;
        case NETCONN_EVT_SENDPLUS:
            s->room = 1;
            break;
        case NETCONN_EVT_SENDMINUS:
            s->room = 0;
            break;
        case NETCONN_EVT_ERROR:
            s->failed = 1;
            break;
        }
        waitq_wake_all(&s->wait);
        poll_notify();
    }
    irq_restore(state);
}

static int error_of(err_t err)
{
    return err == ERR_OK ? 0 : -err_to_errno(err);
}

// The error a connection failed with, as lwIP gives it only once; 0 if it has not failed.
static int failure(struct sock *s)
{
    err_t err = netconn_err(s->conn);

    if (err != ERR_OK) {
        // lwIP says the same of a connection that was refused and of one that was cut later
        if (s->connecting && err == ERR_RST)
            s->error = ECONNREFUSED;
        else if (s->connecting && err == ERR_ABRT)
            s->error = ETIMEDOUT;
        else
            s->error = err_to_errno(err);
    }
    return s->error;
}

static int can_receive(const struct sock *s)
{
    return s->incoming > 0 || s->failed;
}

static int can_send(const struct sock *s)
{
    return s->room || s->failed;
}

// Sleeps until ready(s), a signal (-EINTR) or the end of ticks (-EAGAIN), 0 ticks being no
// limit.
static int wait_for(struct sock *s, int (*ready)(const struct sock *), uint32_t ticks)
{
    uint32_t state = irq_save();
    int woken = 0;

    if (!ready(s))
        woken = waitq_sleep_signal(&s->wait, ticks);
    irq_restore(state);
    return woken == -ETIMEDOUT ? -EAGAIN : woken;
}

static struct sock *sock_of(int fd, struct file **file)
{
    struct file *f = fd_file(fd);

    if (file)
        *file = f;
    return f && f->ops == &socket_ops ? f->data : NULL;
}

static int no_socket(int fd)
{
    return fd_file(fd) ? -ENOTSOCK : -EBADF;
}

static struct sock *sock_new(struct netconn *conn, int type)
{
    struct sock *s = kzalloc(sizeof *s);

    if (s) {
        s->conn = conn;
        s->type = (uint8_t)type;
        s->uid = cred_current()->euid;
        list_init(&s->wait.tasks);
        list_init(&s->link);
    }
    return s;
}

// Gives the calling process a descriptor for the socket; on failure the socket is gone.
static int sock_install(struct sock *s, int flags)
{
    struct file *f = file_alloc(&socket_ops, NULL,
                                PIMIX_O_RDWR | ((flags & PIMIX_SOCK_NONBLOCK) ? PIMIX_O_NONBLOCK : 0));
    int fd = -ENFILE;

    if (f) {
        f->data = s;
        net_lock();
        list_add_tail(&socks, &s->link);
        net_unlock();
        fd = fd_install(f, 0, (flags & PIMIX_SOCK_CLOEXEC) != 0);
        if (fd < 0)
            file_put(f);
        return fd;
    }
    netconn_delete(s->conn);
    kfree(s);
    return fd;
}

int sock_create(int domain, int type, int protocol)
{
    int flags = type & (PIMIX_SOCK_NONBLOCK | PIMIX_SOCK_CLOEXEC);
    enum netconn_type kind;
    int icmp = 0;

    type &= ~flags;
    if (domain != PIMIX_AF_INET)
        return -EAFNOSUPPORT;
    if (type == PIMIX_SOCK_STREAM && (!protocol || protocol == PIMIX_IPPROTO_TCP)) {
        kind = NETCONN_TCP;
    } else if (type == PIMIX_SOCK_DGRAM && (!protocol || protocol == PIMIX_IPPROTO_UDP)) {
        kind = NETCONN_UDP;
    } else if (type == PIMIX_SOCK_DGRAM && protocol == PIMIX_IPPROTO_ICMP) {
        kind = NETCONN_RAW;
        icmp = 1;
    } else if (type == PIMIX_SOCK_RAW && protocol > 0 && protocol < 256) {
        // such a socket sends whatever it is given under any protocol's number
        if (!cred_root())
            return -EPERM;
        kind = NETCONN_RAW;
    } else {
        return -EPROTONOSUPPORT;
    }

    struct netconn *conn = netconn_new_with_proto_and_callback(kind, (u8_t)protocol, changed);
    struct sock *s = conn ? sock_new(conn, type) : NULL;

    if (!s) {
        if (conn)
            netconn_delete(conn);
        return -ENOBUFS;
    }
    s->icmp = (uint8_t)icmp;
    // only a stream has to be connected before there is room to send
    s->room = kind != NETCONN_TCP;
    net_lock();
    netconn_set_nonblocking(conn, 1);
    netconn_set_callback_arg(conn, s);
    net_unlock();
    return sock_install(s, flags);
}

static int address_in(const struct pimix_sockaddr_in *from, size_t size, ip_addr_t *addr, u16_t *port)
{
    if (size < sizeof *from)
        return -EINVAL;
    if (from->family != PIMIX_AF_INET)
        return -EAFNOSUPPORT;
    ip_addr_set_ip4_u32(addr, from->addr);
    *port = lwip_ntohs(from->port);
    return 0;
}

// Stores as much of an address as the program left room for, and how long it really is.
static void address_out(void *to, uint32_t *size, const ip_addr_t *addr, u16_t port)
{
    struct pimix_sockaddr_in a = { .family = PIMIX_AF_INET, .port = lwip_htons(port) };

    if (!to || !size)
        return;
    a.addr = ip_addr_get_ip4_u32(addr);
    memcpy(to, &a, *size < sizeof a ? *size : sizeof a);
    *size = sizeof a;
}

int sock_bind(int fd, const struct pimix_sockaddr_in *address, size_t size)
{
    struct sock *s = sock_of(fd, NULL);
    ip_addr_t addr;
    u16_t port;
    int err;

    if (!s)
        return no_socket(fd);
    err = address_in(address, size, &addr, &port);
    // the ports of the well-known services are root's, so that no user can stand in for one
    if (!err && port && port < 1024 && !cred_root())
        err = -EACCES;
    return err ? err : error_of(netconn_bind(s->conn, &addr, port));
}

int sock_listen(int fd, int backlog)
{
    struct sock *s = sock_of(fd, NULL);

    if (!s)
        return no_socket(fd);
    if (s->type != PIMIX_SOCK_STREAM)
        return -EOPNOTSUPP;
    if (backlog < 1)
        backlog = 1;
    return error_of(netconn_listen_with_backlog(s->conn, (u8_t)(backlog > 255 ? 255 : backlog)));
}

int sock_accept(int fd, void *address, uint32_t *size, int flags)
{
    struct file *f;
    struct sock *s = sock_of(fd, &f);

    if (!s)
        return no_socket(fd);
    if (s->type != PIMIX_SOCK_STREAM)
        return -EOPNOTSUPP;

    struct sock *made = sock_new(NULL, PIMIX_SOCK_STREAM);

    if (!made)
        return -ENOBUFS;
    for (;;) {
        struct netconn *conn = NULL;
        err_t err;

        // the lock keeps lwIP from telling of anything new on the connection between the
        // count being read and the socket taking its place
        net_lock();
        err = netconn_accept(s->conn, &conn);
        if (err == ERR_OK) {
            made->conn = conn;
            made->incoming = (int16_t)(-1 - conn->callback_arg.socket);
            made->room = 1;
            netconn_set_nonblocking(conn, 1);
            netconn_set_callback_arg(conn, made);
        }
        net_unlock();
        if (err == ERR_OK)
            break;

        int woken = err != ERR_WOULDBLOCK ? error_of(err)
                    : (f->flags & PIMIX_O_NONBLOCK) ? -EAGAIN
                    : wait_for(s, can_receive, s->receive_ticks);

        if (!woken && s->failed && !(s->incoming > 0))
            woken = -ECONNABORTED;
        if (woken) {
            kfree(made);
            return woken;
        }
    }

    ip_addr_t addr;
    u16_t port = 0;

    if (address && netconn_peer(made->conn, &addr, &port) == ERR_OK)
        address_out(address, size, &addr, port);
    return sock_install(made, flags);
}

int sock_connect(int fd, const struct pimix_sockaddr_in *address, size_t size)
{
    struct file *f;
    struct sock *s = sock_of(fd, &f);
    ip_addr_t addr;
    u16_t port;
    int err;

    if (!s)
        return no_socket(fd);
    err = address_in(address, size, &addr, &port);
    if (err)
        return err;
    if (s->type != PIMIX_SOCK_STREAM) {
        err = error_of(netconn_connect(s->conn, &addr, port));
        if (!err)
            s->aimed = 1;
        return err;
    }

    if (!s->connecting) {
        err_t started = netconn_connect(s->conn, &addr, port);

        if (started != ERR_INPROGRESS)
            return error_of(started);
        s->connecting = 1;
        if (f->flags & PIMIX_O_NONBLOCK)
            return -EINPROGRESS;
    } else if (f->flags & PIMIX_O_NONBLOCK) {
        if (!can_send(s))
            return -EALREADY;
    }
    // a signal leaves the connection being made, and connect() can be called again for it
    err = wait_for(s, can_send, s->send_ticks);
    if (err)
        return err;
    err = s->failed ? failure(s) : 0;
    s->connecting = 0;
    return err ? -err : 0;
}

// Copies out of what is held and gives lwIP back the room; returns how much.
static size_t take_held(struct sock *s, void *buf, size_t n, int peek)
{
    size_t got = pbuf_copy_partial(s->held, buf, (u16_t)(n > 0xffff ? 0xffff : n), s->held_at);

    if (peek)
        return got;

    size_t skip = s->held_at + got;

    while (s->held && skip >= s->held->len) {
        struct pbuf *first = s->held;

        skip -= first->len;
        s->held = first->next;
        if (s->held)
            pbuf_ref(s->held);
        // frees only the first buffer, since the next now has a holder of its own
        pbuf_free(first);
    }
    s->held_at = (uint16_t)skip;
    return got;
}

static long receive_stream(struct sock *s, void *buf, size_t n, int flags, int nonblock)
{
    size_t done = 0;

    while (done < n) {
        if (s->held) {
            size_t got = take_held(s, (char *)buf + done, n - done, flags & PIMIX_MSG_PEEK);

            done += got;
            if (flags & PIMIX_MSG_PEEK)
                break;
            netconn_tcp_recvd(s->conn, got);
            continue;
        }
        if (s->ended)
            break;

        struct pbuf *p = NULL;
        err_t err = netconn_recv_tcp_pbuf_flags(s->conn, &p, NETCONN_DONTBLOCK | NETCONN_NOAUTORCVD);

        if (err == ERR_OK) {
            if (s->held)
                pbuf_cat(s->held, p);
            else
                s->held = p;
            continue;
        }
        if (err == ERR_WOULDBLOCK && !s->failed) {
            int woken;

            // what has been read is given at once and not held back for more to come
            if (done)
                break;
            woken = nonblock ? -EAGAIN : wait_for(s, can_receive, s->receive_ticks);
            if (woken)
                return woken;
            continue;
        }
        s->ended = 1;
        poll_notify();
        if (err == ERR_CLSD)
            break;
        if (err != ERR_WOULDBLOCK)
            s->error = err_to_errno(err);
        else if (!failure(s))
            s->error = ECONNRESET;
        return done ? (long)done : -s->error;
    }
    return (long)done;
}

static long receive_datagram(struct sock *s, void *buf, size_t n, int flags, int nonblock, void *address,
                             uint32_t *size)
{
    // a datagram that is only looked at cannot be put back, so looking is not offered
    if (flags & PIMIX_MSG_PEEK)
        return -EOPNOTSUPP;
    for (;;) {
        struct netbuf *nb = NULL;
        err_t err = netconn_recv_udp_raw_netbuf_flags(s->conn, &nb, NETCONN_DONTBLOCK);

        if (err == ERR_OK) {
            u16_t skip = 0;

            if (s->icmp)
                skip = (u16_t)((pbuf_get_at(nb->p, 0) & 0x0f) * 4);

            size_t got = pbuf_copy_partial(nb->p, buf, (u16_t)(n > 0xffff ? 0xffff : n), skip);

            address_out(address, size, netbuf_fromaddr(nb), s->type == PIMIX_SOCK_DGRAM && !s->icmp
                                                                ? netbuf_fromport(nb) : 0);
            netbuf_delete(nb);
            return (long)got;
        }
        if (err != ERR_WOULDBLOCK)
            return error_of(err);

        int woken = nonblock ? -EAGAIN : wait_for(s, can_receive, s->receive_ticks);

        if (woken)
            return woken;
        if (s->failed && !(s->incoming > 0))
            return failure(s) ? -s->error : -ECONNRESET;
    }
}

long sock_recvfrom(int fd, void *buf, size_t n, int flags, void *address, uint32_t *size)
{
    struct file *f;
    struct sock *s = sock_of(fd, &f);
    int nonblock;

    if (!s)
        return no_socket(fd);
    nonblock = (f->flags & PIMIX_O_NONBLOCK) || (flags & PIMIX_MSG_DONTWAIT);
    if (s->type != PIMIX_SOCK_STREAM)
        return receive_datagram(s, buf, n, flags, nonblock, address, size);

    long got = receive_stream(s, buf, n, flags, nonblock);
    ip_addr_t addr;
    u16_t port = 0;

    if (got >= 0 && address && netconn_peer(s->conn, &addr, &port) == ERR_OK)
        address_out(address, size, &addr, port);
    return got;
}

static long send_stream(struct sock *s, const void *buf, size_t n, int nonblock)
{
    size_t done = 0;

    while (done < n) {
        size_t written = 0;
        err_t err = netconn_write_partly(s->conn, (const char *)buf + done, n - done,
                                         NETCONN_COPY | NETCONN_DONTBLOCK, &written);

        done += written;
        if (err == ERR_OK && written)
            continue;
        if (err == ERR_OK || err == ERR_WOULDBLOCK) {
            int woken = nonblock ? -EAGAIN : wait_for(s, can_send, s->send_ticks);

            if (woken)
                return done ? (long)done : woken;
            if (!s->failed)
                continue;
            err = ERR_RST;
        }
        if (done)
            break;
        // lwIP's own words for a connection that is not there to write to
        return err == ERR_CLSD || err == ERR_CONN ? -EPIPE : failure(s) ? -s->error : error_of(err);
    }
    return (long)done;
}

static long send_datagram(struct sock *s, const void *buf, size_t n, const struct pimix_sockaddr_in *address,
                          size_t size)
{
    ip_addr_t addr;
    u16_t port = 0;
    int err = address ? address_in(address, size, &addr, &port) : 0;
    struct netbuf *nb;
    err_t sent;

    if (err)
        return err;
    if (!address && !s->aimed)
        return -EDESTADDRREQ;
    if (n > 0xffff)
        return -EMSGSIZE;
    // all that anyone but root sends by ICMP is the request that ping makes
    if (s->icmp && !cred_root() && (n < 8 || ((const uint8_t *)buf)[0] != 8))
        return -EPERM;
    nb = netbuf_new();
    if (!nb || (n && !netbuf_alloc(nb, (u16_t)n))) {
        if (nb)
            netbuf_delete(nb);
        return -ENOBUFS;
    }
    if (n)
        pbuf_take(nb->p, buf, (u16_t)n);
    sent = address ? netconn_sendto(s->conn, nb, &addr, port) : netconn_send(s->conn, nb);
    netbuf_delete(nb);
    return sent == ERR_OK ? (long)n : error_of(sent);
}

long sock_sendto(int fd, const void *buf, size_t n, int flags, const struct pimix_sockaddr_in *address, size_t size)
{
    struct file *f;
    struct sock *s = sock_of(fd, &f);

    if (!s)
        return no_socket(fd);
    if (s->type != PIMIX_SOCK_STREAM)
        return send_datagram(s, buf, n, address, size);
    return send_stream(s, buf, n, (f->flags & PIMIX_O_NONBLOCK) || (flags & PIMIX_MSG_DONTWAIT));
}

int sock_shutdown(int fd, int how)
{
    struct sock *s = sock_of(fd, NULL);

    if (!s)
        return no_socket(fd);
    if (how < PIMIX_SHUT_RD || how > PIMIX_SHUT_RDWR)
        return -EINVAL;
    if (s->type != PIMIX_SOCK_STREAM)
        return 0;
    return error_of(netconn_shutdown(s->conn, how != PIMIX_SHUT_WR, how != PIMIX_SHUT_RD));
}

int sock_name(int fd, void *address, uint32_t *size, int peer)
{
    struct sock *s = sock_of(fd, NULL);
    ip_addr_t addr;
    u16_t port = 0;
    err_t err;

    if (!s)
        return no_socket(fd);
    err = netconn_getaddr(s->conn, &addr, &port, !peer);
    if (err != ERR_OK)
        return error_of(err);
    address_out(address, size, &addr, port);
    return 0;
}

// A time to wait, as programs give it: seconds and microseconds, both 64 bits or both 32.
static uint32_t ticks_of(const void *value, size_t size)
{
    uint64_t us;

    if (size >= 16) {
        const int64_t *v = value;

        us = (uint64_t)v[0] * 1000000 + (uint64_t)v[1];
    } else {
        const int32_t *v = value;

        us = (uint64_t)v[0] * 1000000 + (uint64_t)v[1];
    }
    return (uint32_t)((us * HZ + 999999) / 1000000);
}

int sock_setopt(int fd, int level, int option, const void *value, size_t size)
{
    struct sock *s = sock_of(fd, NULL);
    int on, err = 0;

    if (!s)
        return no_socket(fd);
    if (level == PIMIX_SOL_SOCKET && (option == PIMIX_SO_RCVTIMEO || option == PIMIX_SO_SNDTIMEO)) {
        if (size < 8)
            return -EINVAL;
        if (option == PIMIX_SO_RCVTIMEO)
            s->receive_ticks = ticks_of(value, size);
        else
            s->send_ticks = ticks_of(value, size);
        return 0;
    }
    if (size < sizeof on)
        return -EINVAL;
    memcpy(&on, value, sizeof on);

    net_lock();
    if (!s->conn->pcb.ip) {
        err = -ENOTCONN;
    } else if (level == PIMIX_SOL_SOCKET) {
        u8_t bit = option == PIMIX_SO_REUSEADDR ? SOF_REUSEADDR
                   : option == PIMIX_SO_KEEPALIVE ? SOF_KEEPALIVE
                   : option == PIMIX_SO_BROADCAST ? SOF_BROADCAST : 0;

        if (!bit)
            err = -ENOPROTOOPT;
        else if (on)
            ip_set_option(s->conn->pcb.ip, bit);
        else
            ip_reset_option(s->conn->pcb.ip, bit);
    } else if (level == PIMIX_IPPROTO_IP && option == PIMIX_IP_TTL) {
        s->conn->pcb.ip->ttl = (u8_t)on;
    } else if (level == PIMIX_IPPROTO_TCP && option == PIMIX_TCP_NODELAY && s->type == PIMIX_SOCK_STREAM) {
        if (on)
            tcp_nagle_disable(s->conn->pcb.tcp);
        else
            tcp_nagle_enable(s->conn->pcb.tcp);
    } else {
        err = -ENOPROTOOPT;
    }
    net_unlock();
    return err;
}

int sock_getopt(int fd, int level, int option, void *value, uint32_t *size)
{
    struct sock *s = sock_of(fd, NULL);
    int answer = 0;

    if (!s)
        return no_socket(fd);
    if (level != PIMIX_SOL_SOCKET || *size < sizeof answer)
        return -ENOPROTOOPT;
    switch (option) {
    case PIMIX_SO_ERROR:
        if (s->failed)
            failure(s);
        answer = s->error;
        s->error = 0;
        break;
    case PIMIX_SO_TYPE:
        answer = s->type;
        break;
    default:
        return -ENOPROTOOPT;
    }
    memcpy(value, &answer, sizeof answer);
    *size = sizeof answer;
    return 0;
}

static long file_read(struct file *f, void *buf, size_t n)
{
    struct sock *s = f->data;
    int nonblock = (f->flags & PIMIX_O_NONBLOCK) != 0;

    return s->type == PIMIX_SOCK_STREAM ? receive_stream(s, buf, n, 0, nonblock)
                                        : receive_datagram(s, buf, n, 0, nonblock, NULL, NULL);
}

static long file_write(struct file *f, const void *buf, size_t n)
{
    struct sock *s = f->data;

    return s->type == PIMIX_SOCK_STREAM ? send_stream(s, buf, n, (f->flags & PIMIX_O_NONBLOCK) != 0)
                                        : send_datagram(s, buf, n, NULL, 0);
}

static void file_close(struct file *f)
{
    struct sock *s = f->data;

    net_lock();
    netconn_set_callback_arg(s->conn, NULL);
    list_del(&s->link);
    net_unlock();
    netconn_delete(s->conn);
    if (s->held)
        pbuf_free(s->held);
    kfree(s);
}

// The user of the program whose socket is this connection of lwIP's, found by comparing
// pointers only, since lwIP's own connections (DHCP's and DNS's) keep something else there;
// those, and connections no program has accepted yet, are the kernel's own.
static uint32_t owner(const void *conn)
{
    for (struct list *n = socks.next; n != &socks; n = n->next) {
        const struct sock *s = list_entry(n, struct sock, link);

        if (conn && s->conn == conn)
            return s->uid;
    }
    return 0;
}

// Linux's numbers for lwIP's states, in the order of enum tcp_state.
static const uint8_t linux_state[] = { 7, 10, 2, 3, 1, 4, 5, 8, 11, 9, 6 };

// A line of /proc/net/tcp or udp as Linux writes it, with 0 for the timers and the inode,
// which Pimix does not keep; addresses are in the order of their bytes on the network.
static void show_line(struct proc_text *t, unsigned n, const ip_addr_t *local, u16_t local_port,
                      const ip_addr_t *remote, u16_t remote_port, unsigned state, unsigned send_q, unsigned receive_q,
                      uint32_t uid)
{
    proc_printf(t, "%4u: %08lX:%04X %08lX:%04X %02X %08X:%08X 00:00000000 00000000 %5lu        0 0\n", n,
                (unsigned long)ip4_addr_get_u32(ip_2_ip4(local)), local_port,
                (unsigned long)ip4_addr_get_u32(ip_2_ip4(remote)), remote_port, state, send_q, receive_q,
                (unsigned long)uid);
}

static const char net_header[] =
    "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n";

static void show_tcp_list(struct proc_text *t, unsigned *n, struct tcp_pcb *pcb)
{
    for (; pcb; pcb = pcb->next) {
        // what has been taken from the program and not yet acknowledged, and what has arrived
        // and not yet been taken by it
        unsigned send_q = pcb->state > LISTEN ? (unsigned)(TCP_SND_BUF - tcp_sndbuf(pcb)) : 0;
        unsigned receive_q = pcb->state > LISTEN && pcb->rcv_wnd < TCP_WND ? (unsigned)(TCP_WND - pcb->rcv_wnd) : 0;

        show_line(t, (*n)++, &pcb->local_ip, pcb->local_port, &pcb->remote_ip, pcb->remote_port,
                  linux_state[pcb->state], send_q, receive_q, owner(pcb->callback_arg));
    }
}

static void show_tcp(struct proc_text *t)
{
    unsigned n = 0;

    proc_printf(t, "%s", net_header);
    net_lock();
    for (struct tcp_pcb_listen *l = tcp_listen_pcbs.listen_pcbs; l; l = l->next)
        show_line(t, n++, &l->local_ip, l->local_port, &l->remote_ip, 0, linux_state[LISTEN], 0, 0,
                  owner(l->callback_arg));
    // as on Linux, a socket that has been bound and has not listened or connected is left out
    show_tcp_list(t, &n, tcp_active_pcbs);
    show_tcp_list(t, &n, tcp_tw_pcbs);
    net_unlock();
}

static void show_udp(struct proc_text *t)
{
    unsigned n = 0;

    proc_printf(t, "%s", net_header);
    net_lock();
    for (struct udp_pcb *pcb = udp_pcbs; pcb; pcb = pcb->next) {
        // DHCP's socket is connected to any address, so it still takes datagrams from anyone
        int connected = (pcb->flags & UDP_FLAGS_CONNECTED) && !ip_addr_isany(&pcb->remote_ip);

        show_line(t, n++, &pcb->local_ip, pcb->local_port, &pcb->remote_ip, pcb->remote_port, connected ? 1 : 7, 0,
                  0, owner(pcb->recv_arg));
    }
    net_unlock();
}

int sock_proc_init(void)
{
    int err = proc_add("net/tcp", show_tcp);

    return err ? err : proc_add("net/udp", show_udp);
}

static unsigned file_poll(struct file *f)
{
    const struct sock *s = f->data;

    return (s->incoming > 0 || s->held || s->ended ? PIMIX_POLLIN : 0) | (s->room ? PIMIX_POLLOUT : 0) |
           (s->failed ? PIMIX_POLLERR | PIMIX_POLLIN | PIMIX_POLLOUT : 0);
}

static const struct file_ops socket_ops = {
    .read = file_read,
    .write = file_write,
    .close = file_close,
    .poll = file_poll,
    .kind = 0140000,
};

int sock_resolve(const char *name, uint32_t *address)
{
    ip_addr_t addr;
    err_t err = netconn_gethostbyname(name, &addr);

    if (err != ERR_OK)
        return err == ERR_VAL || err == ERR_ARG ? -ENOENT : error_of(err);
    *address = ip_addr_get_ip4_u32(&addr);
    return 0;
}
