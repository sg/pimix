// memcpy, memmove and memset against the same done a byte at a time, for every way two addresses can be aligned.

#include <stdio.h>
#include <string.h>

#define SIZE 160

static unsigned char from[SIZE], to[SIZE], want[SIZE];

static void fill(unsigned seed)
{
    for (int i = 0; i < SIZE; i++) {
        from[i] = (unsigned char)(i * 7 + seed);
        to[i] = want[i] = (unsigned char)(i * 3 + 101);
    }
}

int main(void)
{
    // so that the compiler does not put its code in place of the calls
    void *(*volatile copy)(void *, const void *, size_t) = memcpy;
    void *(*volatile move)(void *, const void *, size_t) = memmove;
    void *(*volatile set)(void *, int, size_t) = memset;
    int failures = 0;

    for (int d = 8; d < 12; d++) {
        for (int s = 8; s < 12; s++) {
            for (int n = 0; n < 140; n++) {
                fill((unsigned)n);
                for (volatile int i = 0; i < n; i++)
                    want[d + i] = from[s + i];
                failures += copy(to + d, from + s, (size_t)n) != to + d || memcmp(to, want, SIZE) != 0;
            }
        }
    }
    for (int d = 8; d < 12; d++) {
        for (int n = 0; n < 140; n++) {
            fill((unsigned)n);
            for (volatile int i = 0; i < n; i++)
                want[d + i] = 0xc5;
            // only the lowest byte of the value counts
            failures += set(to + d, 0x7c5, (size_t)n) != to + d || memcmp(to, want, SIZE) != 0;
        }
    }
    // the same bytes a little up and down, where they overlap
    for (int by = -9; by <= 9; by++) {
        for (int s = 12; s < 16; s++) {
            for (int n = 0; n < 130; n++) {
                fill((unsigned)n);
                memcpy(want, from, SIZE);
                for (volatile int i = 0; i < n; i++)
                    want[s + by + i] = from[s + i];
                failures += move(from + s + by, from + s, (size_t)n) != from + s + by || memcmp(from, want, SIZE) != 0;
            }
        }
    }
    printf("copy: %d failures\n", failures);
    return failures != 0;
}
