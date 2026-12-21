// ifconfig: prints the network's addresses, or sets them.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <pimix/abi.h>

static const char *text(uint32_t address)
{
    struct in_addr a = { address };

    return inet_ntoa(a);
}

static int usage(void)
{
    fprintf(stderr, "usage: ifconfig\n"
                    "       ifconfig wlan0 ADDRESS [MASK [GATEWAY [DNS]]]\n"
                    "       ifconfig wlan0 dhcp\n");
    return 2;
}

static int show(int fd)
{
    struct pimix_net_if a;
    struct pimix_wifi_status st;

    printf("lo     127.0.0.1  mask 255.0.0.0\n");
    if (ioctl(fd, PIMIX_WIFI_STATUS, &st) < 0 || ioctl(fd, PIMIX_NET_GETIF, &a) < 0) {
        if (errno == ENODEV)
            return 0;
        perror("ifconfig: wlan0");
        return 1;
    }
    if (a.addr) {
        printf("wlan0  %s", text(a.addr));
        printf("  mask %s", text(a.mask));
        if (a.gateway)
            printf("  gateway %s", text(a.gateway));
        if (a.dns[0])
            printf("  dns %s", text(a.dns[0]));
        printf("%s\n", a.dhcp ? "  (dhcp)" : "");
    } else {
        printf("wlan0  no address%s\n", a.dhcp ? " yet (dhcp)" : "");
    }
    printf("       %02x:%02x:%02x:%02x:%02x:%02x", st.mac[0], st.mac[1], st.mac[2], st.mac[3], st.mac[4], st.mac[5]);
    if (st.state > PIMIX_WIFI_DOWN)
        printf("  joined to \"%s\"", st.ssid);
    printf("\n");
    return 0;
}

int main(int argc, char **argv)
{
    int fd = open("/dev/wlan0", O_RDWR);

    // anyone but root may only look
    if (fd < 0 && errno == EACCES)
        fd = open("/dev/wlan0", O_RDONLY);
    struct pimix_net_if a = { 0 };
    uint32_t *part[] = { &a.addr, &a.mask, &a.gateway, &a.dns[0] };

    if (fd < 0) {
        perror("ifconfig: /dev/wlan0");
        return 1;
    }
    if (argc == 1)
        return show(fd);
    if (argc < 3 || argc > 6 || strcmp(argv[1], "wlan0"))
        return usage();
    if (!strcmp(argv[2], "dhcp") && argc == 3) {
        a.dhcp = 1;
    } else {
        a.mask = htonl(0xffffff00);
        for (int i = 2; i < argc; i++) {
            struct in_addr given;

            if (!inet_aton(argv[i], &given)) {
                fprintf(stderr, "ifconfig: %s is not an address\n", argv[i]);
                return 2;
            }
            *part[i - 2] = given.s_addr;
        }
    }
    if (ioctl(fd, PIMIX_NET_SETIF, &a) < 0) {
        perror("ifconfig: wlan0");
        return 1;
    }
    return 0;
}
