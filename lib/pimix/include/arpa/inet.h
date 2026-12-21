#ifndef PIMIX_OVERLAY_ARPA_INET_H
#define PIMIX_OVERLAY_ARPA_INET_H

#include_next <arpa/inet.h>

#include <netinet/in.h>

in_addr_t inet_addr(const char *text);
// 1 if text is an address written as four numbers, which is then stored; 0 if it is not.
int inet_aton(const char *text, struct in_addr *address);
// The address as text, in a buffer that the next call overwrites.
char *inet_ntoa(struct in_addr address);
const char *inet_ntop(int family, const void *address, char *text, socklen_t size);
int inet_pton(int family, const char *text, void *address);

#endif
