// Apart from malloc.c, as programs that have these themselves use its other functions.

#include <errno.h>
#include <stdlib.h>

void *reallocarray(void *p, size_t n, size_t each)
{
    size_t bytes;

    if (__builtin_mul_overflow(n, each, &bytes)) {
        errno = ENOMEM;
        return NULL;
    }
    return realloc(p, bytes);
}

void *reallocf(void *p, size_t bytes)
{
    void *made = realloc(p, bytes);

    if (!made && bytes)
        free(p);
    return made;
}
