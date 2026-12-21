#ifndef PIMIX_NET_SOCKET_H
#define PIMIX_NET_SOCKET_H

#include <stddef.h>
#include <stdint.h>
#include "pimix/abi.h"

// The socket system calls, with addresses the caller has checked the program may use. Each
// returns what the call is to return, a negative error included.
int sock_create(int domain, int type, int protocol);
int sock_bind(int fd, const struct pimix_sockaddr_in *address, size_t size);
int sock_listen(int fd, int backlog);
// address may be NULL; flags are PIMIX_SOCK_NONBLOCK and PIMIX_SOCK_CLOEXEC for the new socket.
int sock_accept(int fd, void *address, uint32_t *size, int flags);
int sock_connect(int fd, const struct pimix_sockaddr_in *address, size_t size);
long sock_recvfrom(int fd, void *buf, size_t n, int flags, void *address, uint32_t *size);
long sock_sendto(int fd, const void *buf, size_t n, int flags, const struct pimix_sockaddr_in *address, size_t size);
int sock_shutdown(int fd, int how);
// The address of this end of the socket, or of the other if peer is set.
int sock_name(int fd, void *address, uint32_t *size, int peer);
int sock_setopt(int fd, int level, int option, const void *value, size_t size);
int sock_getopt(int fd, int level, int option, void *value, uint32_t *size);
// Looks a host up by name, or reads an address written as numbers; -ENOENT if there is no such
// host.
int sock_resolve(const char *name, uint32_t *address);
// Makes /proc/net/tcp and /proc/net/udp, which list the connections as Linux does.
int sock_proc_init(void);

#endif
