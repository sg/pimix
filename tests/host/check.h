#ifndef PIMIX_TESTS_HOST_CHECK_H
#define PIMIX_TESTS_HOST_CHECK_H

#include <stdio.h>

static int check_failures;

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            check_failures++;                                          \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
        }                                                              \
    } while (0)

static inline int check_result(const char *name)
{
    printf("%s: %s\n", name, check_failures ? "FAILED" : "ok");
    return check_failures != 0;
}

#endif
