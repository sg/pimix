// host: prints the address of a host.

#include "netutil.h"

int main(int argc, char **argv)
{
    struct sockaddr_in address;
    int status = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: host NAME...\n");
        return 2;
    }
    for (int i = 1; i < argc; i++) {
        if (net_address("host", argv[i], NULL, SOCK_STREAM, &address) < 0)
            status = 1;
        else
            printf("%s has address %s\n", argv[i], inet_ntoa(address.sin_addr));
    }
    return status;
}
