// crypt(): passwords as PBKDF2 with HMAC-SHA-256, so that what /etc/shadow holds takes long
// to try guesses against.

#include <crypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct sha256 {
    uint32_t h[8];
    uint8_t block[64];
    uint64_t length;
};

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t rotr(uint32_t x, unsigned n)
{
    return x >> n | x << (32 - n);
}

static void compress(uint32_t h[8], const uint8_t block[64])
{
    uint32_t w[64], s[8];

    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)block[4 * i] << 24 | (uint32_t)block[4 * i + 1] << 16 | (uint32_t)block[4 * i + 2] << 8 | block[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t a = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ w[i - 15] >> 3;
        uint32_t b = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ w[i - 2] >> 10;

        w[i] = w[i - 16] + a + w[i - 7] + b;
    }
    memcpy(s, h, sizeof s);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = s[7] + (rotr(s[4], 6) ^ rotr(s[4], 11) ^ rotr(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + K[i] + w[i];
        uint32_t t2 = (rotr(s[0], 2) ^ rotr(s[0], 13) ^ rotr(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));

        memmove(s + 1, s, 7 * sizeof s[0]);
        s[4] += t1;
        s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++)
        h[i] += s[i];
}

static void sha256_start(struct sha256 *c)
{
    static const uint32_t start[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };

    memcpy(c->h, start, sizeof start);
    c->length = 0;
}

static void sha256_add(struct sha256 *c, const void *data, size_t n)
{
    const uint8_t *p = data;

    while (n) {
        size_t at = c->length % 64, take = 64 - at < n ? 64 - at : n;

        memcpy(c->block + at, p, take);
        c->length += take;
        p += take;
        n -= take;
        if (c->length % 64 == 0)
            compress(c->h, c->block);
    }
}

static void sha256_end(struct sha256 *c, uint8_t out[32])
{
    uint64_t bits = c->length * 8;
    uint8_t tail[72] = { 0x80 };
    // up to a whole block, with the length in its last eight bytes
    size_t pad = (c->length % 64 < 56 ? 56 : 120) - c->length % 64;

    for (int i = 0; i < 8; i++)
        tail[pad + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_add(c, tail, pad + 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(c->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)c->h[i];
    }
}

// HMAC with the key already taken in: the two states that every use of the key starts from.
struct hmac {
    struct sha256 inner, outer;
};

static void hmac_key(struct hmac *h, const uint8_t *key, size_t n)
{
    uint8_t pad[64] = { 0 }, hashed[32];

    if (n > 64) {
        struct sha256 c;

        sha256_start(&c);
        sha256_add(&c, key, n);
        sha256_end(&c, hashed);
        key = hashed;
        n = 32;
    }
    memcpy(pad, key, n);
    for (int i = 0; i < 64; i++)
        pad[i] ^= 0x36;
    sha256_start(&h->inner);
    sha256_add(&h->inner, pad, 64);
    for (int i = 0; i < 64; i++)
        pad[i] ^= 0x36 ^ 0x5c;
    sha256_start(&h->outer);
    sha256_add(&h->outer, pad, 64);
}

static void hmac(const struct hmac *h, const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len, uint8_t out[32])
{
    struct sha256 c = h->inner;

    sha256_add(&c, a, a_len);
    sha256_add(&c, b, b_len);
    sha256_end(&c, out);
    c = h->outer;
    sha256_add(&c, out, 32);
    sha256_end(&c, out);
}

#define PREFIX     "$pbkdf2-sha256$"
#define SALT_MAX   32
#define ROUNDS_MAX 1000000

char *crypt(const char *key, const char *setting)
{
    static char result[sizeof PREFIX + 10 + SALT_MAX + 2 + 64];
    static const uint8_t first_block[4] = { 0, 0, 0, 1 };
    uint8_t u[32], sum[32];
    struct hmac h;
    char *end;

    if (strncmp(setting, PREFIX, sizeof PREFIX - 1))
        return NULL;

    const char *salt = setting + sizeof PREFIX - 1;
    long rounds = strtol(salt, &end, 10);

    if (rounds < 1 || rounds > ROUNDS_MAX || *end != '$')
        return NULL;
    salt = end + 1;

    size_t salt_len = strcspn(salt, "$");

    if (!salt_len || salt_len > SALT_MAX)
        return NULL;
    hmac_key(&h, (const uint8_t *)key, strlen(key));
    hmac(&h, (const uint8_t *)salt, salt_len, first_block, sizeof first_block, u);
    memcpy(sum, u, sizeof sum);
    for (long i = 1; i < rounds; i++) {
        hmac(&h, u, sizeof u, NULL, 0, u);
        for (int j = 0; j < 32; j++)
            sum[j] ^= u[j];
    }

    int at = snprintf(result, sizeof result, PREFIX "%ld$%.*s$", rounds, (int)salt_len, salt);

    for (int i = 0; i < 32; i++)
        at += snprintf(result + at, sizeof result - (size_t)at, "%02x", sum[i]);
    return result;
}
