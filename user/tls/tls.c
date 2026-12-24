// tls: joins its input and output to a network connection that is encrypted, once the server has
// shown a certificate for its name that an authority this system trusts has signed.
//
// wget runs it for https, so that only this program holds the 150 KB of Mbed TLS.

#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <time.h>

#include <mbedtls/asn1.h>
#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/platform.h>
#include <mbedtls/platform_time.h>
#include <mbedtls/ssl.h>
#include <psa/crypto.h>

#include "../bin/netutil.h"

// exit status when the server ended the connection without the mark that nothing was cut off
#define UNMARKED_END 3

// The certificates of the authorities that are trusted, as PEM text. The first of these files that
// there is counts, so that a newer list can take the place of the firmware's.
static const char *const lists[] = { "/etc/ssl/cert.pem", "/lib/ssl/cert.pem" };
static const char *list;
// whether reading and writing the network may wait, as they may until the connection is made
static int may_wait = 1;

static int usage(void)
{
    fprintf(stderr, "usage: tls [-kv] [-C FILE] HOST PORT\n");
    return 2;
}

int mbedtls_hardware_poll(void *data, unsigned char *out, size_t size, size_t *got)
{
    int fd = open("/dev/urandom", O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, out, size);

    (void)data;
    if (fd >= 0)
        close(fd);
    if (n <= 0)
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    *got = (size_t)n;
    return 0;
}

mbedtls_ms_time_t mbedtls_ms_time(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (mbedtls_ms_time_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int network_send(void *fd, const unsigned char *buf, size_t n)
{
    ssize_t sent = send(*(int *)fd, buf, n, MSG_NOSIGNAL);

    if (sent >= 0)
        return (int)sent;
    return errno == EINTR ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int network_receive(void *fd, unsigned char *buf, size_t n)
{
    ssize_t got = recv(*(int *)fd, buf, n, may_wait ? 0 : MSG_DONTWAIT);

    if (got >= 0)
        return (int)got;
    return errno == EINTR || errno == EAGAIN ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

// Whether a certificate is for the holder whose encoded name is given. It is only taken apart as
// far as that, which is much quicker than having Mbed TLS read each one in the list.
static int is_for(unsigned char *der, size_t size, const mbedtls_x509_buf *name)
{
    unsigned char *p = der, *end = der + size, *start;
    size_t n;

    if (mbedtls_asn1_get_tag(&p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) ||
        mbedtls_asn1_get_tag(&p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE))
        return 0;
    // the version, which the oldest certificates do not have
    if (!mbedtls_asn1_get_tag(&p, end, &n, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED))
        p += n;
    if (mbedtls_asn1_get_tag(&p, end, &n, MBEDTLS_ASN1_INTEGER))
        return 0;
    p += n;
    // the kind of signature, the issuer and the dates, and then the holder
    for (int i = 0; i < 3; i++) {
        if (mbedtls_asn1_get_tag(&p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE))
            return 0;
        p += n;
    }
    start = p;
    if (mbedtls_asn1_get_tag(&p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE))
        return 0;
    p += n;
    return (size_t)(p - start) == name->len && !memcmp(start, name->p, name->len);
}

// Called by Mbed TLS for the authorities that may have signed a certificate, which it frees.
static int find_authorities(void *data, const mbedtls_x509_crt *child, mbedtls_x509_crt **found)
{
    static unsigned char der[4096];
    static char text[6144], line[128];
    size_t length = 0, size;
    int within = 0, err = 0;
    FILE *f = fopen(list, "r");

    (void)data;
    *found = NULL;
    while (f && !err && fgets(line, sizeof line, f)) {
        size_t n = strcspn(line, "\r\n");

        if (!strncmp(line, "-----BEGIN CERTIFICATE", 22)) {
            within = 1;
            length = 0;
        } else if (!strncmp(line, "-----END", 8)) {
            if (within && !mbedtls_base64_decode(der, sizeof der, &size, (unsigned char *)text, length) &&
                is_for(der, size, &child->issuer_raw)) {
                if (!*found) {
                    *found = mbedtls_calloc(1, sizeof **found);
                    if (!*found)
                        err = MBEDTLS_ERR_X509_ALLOC_FAILED;
                    else
                        mbedtls_x509_crt_init(*found);
                }
                // each is added after those before it
                if (!err && mbedtls_x509_crt_parse_der(*found, der, size) == MBEDTLS_ERR_X509_ALLOC_FAILED)
                    err = MBEDTLS_ERR_X509_ALLOC_FAILED;
            }
            within = 0;
        } else if (within) {
            if (length + n > sizeof text) {
                within = 0;
                continue;
            }
            memcpy(text + length, line, n);
            length += n;
        }
    }
    if (f)
        fclose(f);
    // an empty certificate, left when the only one that matched could not be read
    if (*found && !(*found)->raw.p) {
        mbedtls_free(*found);
        *found = NULL;
    }
    return err;
}

// Which date the clock here is on the wrong side of, if there is one.
static struct {
    uint32_t why;
    mbedtls_x509_time date;
} wrong_time;

// Called by Mbed TLS for each certificate from the authority's to the server's own, with what is
// wrong with it.
static int look_at(void *data, mbedtls_x509_crt *cert, int depth, uint32_t *why)
{
    (void)data;
    (void)depth;
    if (*why & MBEDTLS_X509_BADCERT_EXPIRED) {
        wrong_time.why = MBEDTLS_X509_BADCERT_EXPIRED;
        wrong_time.date = cert->valid_to;
    } else if (*why & MBEDTLS_X509_BADCERT_FUTURE) {
        wrong_time.why = MBEDTLS_X509_BADCERT_FUTURE;
        wrong_time.date = cert->valid_from;
    }
    return 0;
}

// Says why the server's certificate was not accepted.
static void refused(const char *host, uint32_t why)
{
    if (wrong_time.why) {
        time_t now = time(NULL);
        struct tm *t = gmtime(&now);

        fprintf(stderr, "tls: %s: the certificate %s %04d-%02d-%02d, and the clock here says %04d-%02d-%02d (ntpdate sets it)\n",
                host, wrong_time.why == MBEDTLS_X509_BADCERT_EXPIRED ? "expired on" : "is not valid until",
                wrong_time.date.year, wrong_time.date.mon, wrong_time.date.day, t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
    }
    if (why & MBEDTLS_X509_BADCERT_CN_MISMATCH)
        fprintf(stderr, "tls: %s: the certificate is for another name\n", host);
    if (why & MBEDTLS_X509_BADCERT_NOT_TRUSTED)
        fprintf(stderr, "tls: %s: the certificate is not signed by an authority in %s\n", host, list);
    if (why & ~(uint32_t)(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE | MBEDTLS_X509_BADCERT_CN_MISMATCH |
                          MBEDTLS_X509_BADCERT_NOT_TRUSTED))
        fprintf(stderr, "tls: %s: the certificate is not one to rely on (0x%lx)\n", host, (unsigned long)why);
}

static int failed(const char *host, int err)
{
    if (err == MBEDTLS_ERR_SSL_ALLOC_FAILED || err == MBEDTLS_ERR_X509_ALLOC_FAILED || err == MBEDTLS_ERR_MPI_ALLOC_FAILED ||
        err == PSA_ERROR_INSUFFICIENT_MEMORY)
        fprintf(stderr, "tls: %s: %s\n", host, strerror(ENOMEM));
    else if (err == MBEDTLS_ERR_SSL_INTERNAL_ERROR && errno)
        fprintf(stderr, "tls: %s: %s\n", host, strerror(errno));
    else if (err == MBEDTLS_ERR_SSL_INVALID_RECORD)
        fprintf(stderr, "tls: %s: this port does not use TLS\n", host);
    else if (err == MBEDTLS_ERR_SSL_CONN_EOF)
        fprintf(stderr, "tls: %s: the server closed the connection\n", host);
    else if (err == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE)
        fprintf(stderr, "tls: %s: the server refused to go on\n", host);
    else
        fprintf(stderr, "tls: %s: no secure connection could be made (-0x%x)\n", host, (unsigned)-err);
    return 1;
}

// Passes everything on both ways until the server ends the connection; returns the exit status.
static int join(mbedtls_ssl_context *ssl, int fd, const char *host)
{
    static unsigned char buf[4096];
    int input_open = 1;

    for (;;) {
        struct pollfd p[2] = { { .fd = fd, .events = POLLIN }, { .fd = input_open ? 0 : -1, .events = POLLIN } };
        int n;

        // what has been taken from the network and not yet passed on is nothing poll knows of
        if (poll(p, 2, mbedtls_ssl_check_pending(ssl) ? 0 : -1) < 0) {
            if (errno == EINTR)
                continue;
            perror("tls: poll");
            return 1;
        }
        if (p[0].revents || mbedtls_ssl_check_pending(ssl)) {
            errno = 0;
            n = mbedtls_ssl_read(ssl, buf, sizeof buf);
            if (n > 0) {
                if (write_all(1, buf, (size_t)n) < 0) {
                    perror("tls: write");
                    return 1;
                }
            } else if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                return 0;
            } else if (n == 0 || n == MBEDTLS_ERR_SSL_CONN_EOF) {
                return UNMARKED_END;
            } else if (n != MBEDTLS_ERR_SSL_WANT_READ && n != MBEDTLS_ERR_SSL_WANT_WRITE) {
                return failed(host, n);
            }
        }
        if (p[1].revents) {
            ssize_t got = read(0, buf, sizeof buf);

            for (ssize_t sent = 0; sent < got;) {
                errno = 0;
                n = mbedtls_ssl_write(ssl, buf + sent, (size_t)(got - sent));
                if (n > 0)
                    sent += n;
                else if (n != MBEDTLS_ERR_SSL_WANT_WRITE && n != MBEDTLS_ERR_SSL_WANT_READ)
                    return failed(host, n);
            }
            // The server is not told of the end of the input: many take that as the end of the
            // whole connection and never answer.
            if (got == 0 || (got < 0 && errno != EINTR))
                input_open = 0;
        }
    }
}

int main(int argc, char **argv)
{
    static mbedtls_ssl_context ssl;
    static mbedtls_ssl_config conf;
    static mbedtls_entropy_context entropy;
    static mbedtls_ctr_drbg_context random;
    int check = 1, verbose = 0, opt, fd, err;
    const char *host;

    while ((opt = getopt(argc, argv, "kvC:")) != -1) {
        switch (opt) {
        case 'k':
            check = 0;
            break;
        case 'v':
            verbose = 1;
            break;
        case 'C':
            list = optarg;
            break;
        default:
            return usage();
        }
    }
    if (argc - optind != 2)
        return usage();
    host = argv[optind];
    for (unsigned i = 0; !list && i < sizeof lists / sizeof lists[0]; i++)
        if (access(lists[i], F_OK) == 0)
            list = lists[i];
    if (check && (!list || access(list, R_OK) < 0)) {
        fprintf(stderr, "tls: %s: %s\n", list ? list : lists[1], strerror(errno));
        return 1;
    }

    fd = net_connect("tls", host, argv[optind + 1]);
    if (fd < 0)
        return 1;

    errno = 0;
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&random);
    if ((err = mbedtls_ctr_drbg_seed(&random, mbedtls_entropy_func, &entropy, NULL, 0)) || (err = psa_crypto_init()) ||
        (err = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                           MBEDTLS_SSL_PRESET_DEFAULT)))
        return failed(host, err);
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &random);
    mbedtls_ssl_conf_authmode(&conf, check ? MBEDTLS_SSL_VERIFY_REQUIRED : MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_ca_cb(&conf, find_authorities, NULL);
    mbedtls_ssl_conf_verify(&conf, look_at, NULL);
    if ((err = mbedtls_ssl_setup(&ssl, &conf)) || (err = mbedtls_ssl_set_hostname(&ssl, host)))
        return failed(host, err);
    mbedtls_ssl_set_bio(&ssl, &fd, network_send, network_receive, NULL);

    do {
        errno = 0;
        err = mbedtls_ssl_handshake(&ssl);
    } while (err == MBEDTLS_ERR_SSL_WANT_READ || err == MBEDTLS_ERR_SSL_WANT_WRITE);
    if (err) {
        uint32_t why = mbedtls_ssl_get_verify_result(&ssl);

        // all ones when it did not come to that
        if (check && why && why != (uint32_t)-1) {
            refused(host, why);
            return 1;
        }
        return failed(host, err);
    }
    if (verbose)
        fprintf(stderr, "tls: %s: %s, %s, certificate %s\n", host, mbedtls_ssl_get_version(&ssl),
                mbedtls_ssl_get_ciphersuite(&ssl), check ? "checked" : "not checked");
    may_wait = 0;
    err = join(&ssl, fd, host);
    if (err == 0 || err == UNMARKED_END)
        mbedtls_ssl_close_notify(&ssl);
    return err;
}
