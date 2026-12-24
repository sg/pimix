// Pimix has no Unix sockets, but Dropbear has code for them in what it always compiles.
#ifndef PIMIX_SSH_SYS_UN_H
#define PIMIX_SSH_SYS_UN_H

#include <stddef.h>
#include <sys/socket.h>

#define AF_UNIX 1
#define AF_MAX 46

struct sockaddr_un {
    sa_family_t sun_family;
    char sun_path[108];
};

struct iovec {
    void *iov_base;
    size_t iov_len;
};

#endif
