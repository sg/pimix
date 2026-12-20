// The same question as probe.c, asked of picolibc: does a C library built as
// position-independent code with a fixed data register work when its text and data are
// placed independently?

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int passed, failed;
static jmp_buf jump;

static void check(const char *name, int ok)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", name);
    if (ok)
        passed++;
    else
        failed++;
}

static int compare(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

int main(void)
{
    char text[64];
    int values[] = { 5, 3, 9, 1, 7 };
    const double pi = 3.14159265358979323846;

    snprintf(text, sizeof text, "%d %s %5.2f %llu", -42, "str", pi, 1234567890123ULL);
    check("snprintf", strcmp(text, "-42 str  3.14 1234567890123") == 0);

    qsort(values, 5, sizeof values[0], compare);
    check("qsort with a callback", values[0] == 1 && values[4] == 9);

    char *block = malloc(1000);
    check("malloc", block != NULL);
    if (block) {
        memset(block, 'x', 999);
        block[999] = '\0';
        check("heap memory", strlen(block) == 999);
        free(block);
    }

    errno = 0;
    long big = strtol("99999999999999", NULL, 10);
    check("errno", errno == ERANGE && big == LONG_MAX);
    check("strtod", strtod("2.5e3", NULL) == 2500.0);
    check("math", fabs(sqrt(2.0) * sqrt(2.0) - 2.0) < 1e-12 && fabs(sin(pi / 6) - 0.5) < 1e-12);
    check("ctype", isdigit('7') && toupper('q') == 'Q' && !isalpha('1'));

    volatile int stage = 0;
    if (setjmp(jump) == 0) {
        stage = 1;
        longjmp(jump, 5);
    } else {
        stage += 1;
    }
    check("setjmp and longjmp", stage == 2);

    check("stdio streams", stdout != stderr && fprintf(stderr, "to stderr\n") == 10);

    printf("passed %d failed %d\n", passed, failed);
    fflush(stdout);
    return failed;
}
