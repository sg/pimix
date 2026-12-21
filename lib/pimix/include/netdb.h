#ifndef PIMIX_NETDB_H
#define PIMIX_NETDB_H

#include <netinet/in.h>

struct hostent {
    char *h_name;
    char **h_aliases;
    int h_addrtype;
    int h_length;
    char **h_addr_list;
};
#define h_addr h_addr_list[0]

// NULL if there is no such host; the answer is overwritten by the next call.
struct hostent *gethostbyname(const char *name);

struct addrinfo {
    int ai_flags;
    int ai_family;
    int ai_socktype;
    int ai_protocol;
    socklen_t ai_addrlen;
    struct sockaddr *ai_addr;
    char *ai_canonname;
    struct addrinfo *ai_next;
};

#define AI_PASSIVE      0x01
#define AI_NUMERICHOST  0x04
#define AI_NUMERICSERV  0x400

#define EAI_AGAIN       (-3)
#define EAI_FAIL        (-4)
#define EAI_FAMILY      (-6)
#define EAI_MEMORY      (-10)
#define EAI_NONAME      (-2)
#define EAI_SERVICE     (-8)
#define EAI_SYSTEM      (-11)

// A host is a name or an address written as numbers; a service is a port number, or one of the
// few names in the library's own table. One address is returned, an IPv4 one.
int getaddrinfo(const char *host, const char *service, const struct addrinfo *hints, struct addrinfo **result);
void freeaddrinfo(struct addrinfo *result);
const char *gai_strerror(int error);

#endif
