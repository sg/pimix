// wifi: joins and leaves wireless networks, and lists the ones in range.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <pimix/abi.h>

// The network to join when the system starts: a line "ssid=NAME" and, for a network that
// asks for one, "key=KEY" and "security=wpa2".
#define REMEMBERED "/etc/wifi.conf"

static const char *const securities[] = { "", "wpa", "wpa2", "wpa3", "wpa2+wpa", "wpa3+wpa2" };

static int usage(void)
{
    fprintf(stderr, "usage: wifi [status]                     what the radio is doing\n"
                    "       wifi scan                         the networks in range\n"
                    "       wifi join [-n] [-s SECURITY] [-t SECONDS] NAME [KEY]\n"
                    "                                         asks for the key if none is given; -n does\n"
                    "                                         not remember the network for next time;\n"
                    "                                         SECURITY is wpa, wpa2, wpa3, wpa2+wpa or\n"
                    "                                         wpa3+wpa2, and wpa2 if not given\n"
                    "       wifi up                           joins the remembered network\n"
                    "       wifi leave                        leaves, and remembers it still\n"
                    "       wifi forget                       leaves and forgets\n");
    return 2;
}

static int failed(const char *what)
{
    if (errno == ENODEV)
        fprintf(stderr, "wifi: the radio does not answer\n");
    else
        fprintf(stderr, "wifi: %s: %s\n", what, strerror(errno));
    return 1;
}

static int show(int fd)
{
    static const char *const states[] = { "not joined to a network", "joining", "joined, with no address yet", "joined" };
    struct pimix_wifi_status st;

    if (ioctl(fd, PIMIX_WIFI_STATUS, &st) < 0)
        return failed("status");
    if (st.state < 0) {
        printf("the radio does not answer\n");
        return 1;
    }
    if (st.state == PIMIX_WIFI_DOWN)
        printf("%s\n", states[0]);
    else
        printf("%s: \"%s\", signal %d dBm\n", states[st.state], st.ssid, (int)st.rssi);
    return st.state == PIMIX_WIFI_UP ? 0 : 1;
}

static int scan(int fd)
{
    static struct pimix_wifi_network found[24];
    struct pimix_wifi_scan want = { .found = found, .max = sizeof found / sizeof found[0] };

    if (ioctl(fd, PIMIX_WIFI_SCAN, &want) < 0)
        return failed("scan");
    if (!want.count)
        printf("no networks in range\n");
    for (uint32_t i = 0; i < want.count; i++)
        printf("%4d dBm  channel %-2u  %-4s  %s\n", found[i].rssi, found[i].channel, found[i].secure ? "key" : "open",
               found[i].ssid);
    return 0;
}

// Reads a line from the terminal without showing it.
static void ask(const char *prompt, char *answer, size_t size)
{
    struct termios was, quiet;
    int shown = tcgetattr(0, &was) == 0;

    fputs(prompt, stderr);
    if (shown) {
        quiet = was;
        quiet.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(0, TCSAFLUSH, &quiet);
    }
    if (!fgets(answer, (int)size, stdin))
        answer[0] = 0;
    answer[strcspn(answer, "\n")] = 0;
    if (shown) {
        tcsetattr(0, TCSAFLUSH, &was);
        fputc('\n', stderr);
    }
}

static int join(int fd, struct pimix_wifi_join *want)
{
    if (ioctl(fd, PIMIX_WIFI_JOIN, want) == 0) {
        struct pimix_net_if a;

        if (ioctl(fd, PIMIX_NET_GETIF, &a) == 0)
            printf("joined \"%s\", address %s\n", want->ssid, inet_ntoa((struct in_addr){ a.addr }));
        return 0;
    }
    if (errno == ENOENT)
        fprintf(stderr, "wifi: no network called \"%s\" is in range\n", want->ssid);
    else if (errno == EACCES)
        fprintf(stderr, "wifi: \"%s\" does not accept the key\n", want->ssid);
    else if (errno == ETIMEDOUT)
        fprintf(stderr, "wifi: \"%s\" was joined but gave no address in time\n", want->ssid);
    else
        return failed(want->ssid);
    return 1;
}

static int remember(const struct pimix_wifi_join *want)
{
    // the key is in it, so nobody else may read it
    int fd = open(REMEMBERED, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "w");

    if (!f) {
        fprintf(stderr, "wifi: joined, but not remembered: %s: %s\n", REMEMBERED, strerror(errno));
        return 1;
    }
    fprintf(f, "ssid=%s\n", want->ssid);
    if (want->key[0])
        fprintf(f, "key=%s\nsecurity=%s\n", want->key, securities[want->security ? want->security : PIMIX_WIFI_WPA2]);
    return fclose(f) ? 1 : 0;
}

static int security_of(const char *name)
{
    for (unsigned i = 1; i < sizeof securities / sizeof securities[0]; i++) {
        if (!strcmp(name, securities[i]))
            return (int)i;
    }
    return -1;
}

// 0 with *want filled in, or 1 after saying what is wrong.
static int remembered(struct pimix_wifi_join *want)
{
    FILE *f = fopen(REMEMBERED, "r");
    char line[160];

    if (!f) {
        fprintf(stderr, "wifi: no network is remembered; \"wifi join NAME\" remembers one\n");
        return 1;
    }
    while (fgets(line, sizeof line, f)) {
        char *value = strchr(line, '=');

        line[strcspn(line, "\n")] = 0;
        if (!value || line[0] == '#')
            continue;
        *value++ = 0;
        if (!strcmp(line, "ssid"))
            snprintf(want->ssid, sizeof want->ssid, "%s", value);
        else if (!strcmp(line, "key"))
            snprintf(want->key, sizeof want->key, "%s", value);
        else if (!strcmp(line, "security") && security_of(value) > 0)
            want->security = (uint32_t)security_of(value);
    }
    fclose(f);
    if (!want->ssid[0]) {
        fprintf(stderr, "wifi: %s has no line \"ssid=NAME\"\n", REMEMBERED);
        return 1;
    }
    return 0;
}

// Joins the remembered network, unless it is joined already.
static int up(int fd, struct pimix_wifi_join *want)
{
    struct pimix_wifi_status st;

    if (remembered(want))
        return 1;
    if (ioctl(fd, PIMIX_WIFI_STATUS, &st) == 0 && st.state == PIMIX_WIFI_UP && !strcmp(st.ssid, want->ssid))
        return 0;
    return join(fd, want);
}

int main(int argc, char **argv)
{
    int fd = open("/dev/wlan0", O_RDWR);

    // anyone but root may only look
    if (fd < 0 && errno == EACCES)
        fd = open("/dev/wlan0", O_RDONLY);
    struct pimix_wifi_join want = { .timeout_ms = 30000 };
    int keep = 1, opt;

    if (fd < 0) {
        perror("wifi: /dev/wlan0");
        return 1;
    }
    if (argc == 1 || !strcmp(argv[1], "status"))
        return argc > 2 ? usage() : show(fd);
    if (!strcmp(argv[1], "scan") && argc == 2)
        return scan(fd);
    if (!strcmp(argv[1], "up") && argc == 2)
        return up(fd, &want);
    if ((!strcmp(argv[1], "leave") || !strcmp(argv[1], "forget")) && argc == 2) {
        if (argv[1][0] == 'f' && unlink(REMEMBERED) < 0 && errno != ENOENT)
            return failed(REMEMBERED);
        return ioctl(fd, PIMIX_WIFI_LEAVE, 0) < 0 ? failed("leave") : 0;
    }
    if (strcmp(argv[1], "join"))
        return usage();

    argv++;
    argc--;
    while ((opt = getopt(argc, argv, "ns:t:")) != -1) {
        switch (opt) {
        case 'n':
            keep = 0;
            break;
        case 's':
            if (security_of(optarg) < 0)
                return usage();
            want.security = (uint32_t)security_of(optarg);
            break;
        case 't':
            want.timeout_ms = (uint32_t)atoi(optarg) * 1000;
            break;
        default:
            return usage();
        }
    }
    if (argc - optind < 1 || argc - optind > 2)
        return usage();
    if (strlen(argv[optind]) > PIMIX_WIFI_SSID_MAX || (argc - optind == 2 && strlen(argv[optind + 1]) > PIMIX_WIFI_KEY_MAX)) {
        fprintf(stderr, "wifi: a name is 32 characters at most and a key 64\n");
        return 2;
    }
    strcpy(want.ssid, argv[optind]);
    if (argc - optind == 2)
        strcpy(want.key, argv[optind + 1]);
    else
        ask("Key (nothing for a network without one): ", want.key, sizeof want.key);
    if (join(fd, &want))
        return 1;
    return keep ? remember(&want) : 0;
}
