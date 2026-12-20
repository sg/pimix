// Uses most of the memory a program is given, then asks for more than there is.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;

#define CHECK(cond)                                           \
    do {                                                      \
        if (!(cond)) {                                        \
            failures++;                                       \
            printf("FAIL heap: %s (line %d)\n", #cond, __LINE__); \
        }                                                     \
    } while (0)

int main(void)
{
    enum { BLOCKS = 12, SIZE = 4000 };
    unsigned char *block[BLOCKS];

    // 48 KB of the 64 KB that heap and stack share
    for (int i = 0; i < BLOCKS; i++) {
        block[i] = malloc(SIZE);
        CHECK(block[i] != NULL);
        if (block[i])
            memset(block[i], i + 1, SIZE);
    }
    for (int i = 0; i < BLOCKS; i++) {
        CHECK(block[i] && block[i][0] == i + 1 && block[i][SIZE - 1] == i + 1);
        free(block[i]);
    }

    // more than is left must be refused, not granted over the stack
    errno = 0;
    CHECK(malloc(200000) == NULL);
    CHECK(errno == ENOMEM);
    CHECK(sbrk(1 << 20) == (void *)-1);

    // the heap may come to within a little of the stack pointer and no closer
    char *end = sbrk(0);
    char here;
    CHECK(end != (char *)-1 && end < &here);
    CHECK(sbrk(&here - end) == (void *)-1);

    void *again = malloc(SIZE);
    CHECK(again != NULL);
    free(again);

    printf("heap: %d failures\n", failures);
    return failures != 0;
}
