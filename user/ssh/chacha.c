// ChaCha for Dropbear in place of LibTomCrypt's, which works by single bytes and takes most of the time
// of a copy over ssh.

#include <stdbool.h>

#include "tomcrypt.h"

void chacha20_block(unsigned char *out, const unsigned char *in, const ulong32 state[16]);

int chacha_crypt(chacha_state *st, const unsigned char *in, unsigned long inlen, unsigned char *out)
{
    if (!inlen)
        return CRYPT_OK;
    LTC_ARGCHK(st && in && out);
    LTC_ARGCHK(st->ivlen && st->rounds == 20);

    for (; st->ksleft && inlen; inlen--)
        *out++ = *in++ ^ st->kstream[64 - st->ksleft--];

    while (inlen) {
        bool whole = inlen >= 64;
        if (whole) {
            chacha20_block(out, in, st->input);
        } else {
            memset(st->kstream, 0, 64);
            chacha20_block(st->kstream, st->kstream, st->input);
        }
        if (!++st->input[12] && (st->ivlen != 8 || !++st->input[13]))
            return CRYPT_OVERFLOW;
        if (!whole) {
            for (unsigned long i = 0; i < inlen; i++)
                out[i] = in[i] ^ st->kstream[i];
            st->ksleft = 64 - inlen;
            break;
        }
        in += 64;
        out += 64;
        inlen -= 64;
    }
    return CRYPT_OK;
}
