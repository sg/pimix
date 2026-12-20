// test and [: conditions on strings, numbers and files.

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sh.h"

struct test {
    const char *name;
    char **args;
    int at;
    int count;
    // 1 for a condition that cannot be understood, 2 once a message has said why
    int error;
};

static int test_or(struct test *t);

static int is_unary(const char *s)
{
    return s[0] == '-' && s[1] && !s[2] && strchr("bcdefghkLnprSstuwxz", s[1]);
}

static int is_binary(const char *s)
{
    static const char *const ops[] = { "=", "==", "!=", "<", ">", "-eq", "-ne", "-lt", "-le", "-gt", "-ge",
                                       "-nt", "-ot", "-ef" };

    for (unsigned i = 0; i < sizeof ops / sizeof ops[0]; i++)
        if (strcmp(s, ops[i]) == 0)
            return 1;
    return 0;
}

static int unary(struct test *t, const char *op, const char *arg)
{
    struct stat st;

    switch (op[1]) {
    case 'n': return *arg != 0;
    case 'z': return *arg == 0;
    case 't': {
        char *end;
        long fd = strtol(arg, &end, 10);

        if (!*arg || *end) {
            t->error = 1;
            return 0;
        }
        return isatty((int)fd);
    }
    case 'r': return access(arg, R_OK) == 0;
    case 'w': return access(arg, W_OK) == 0;
    case 'x': return access(arg, X_OK) == 0;
    case 'L':
    case 'h': return lstat(arg, &st) == 0 && S_ISLNK(st.st_mode);
    }
    if (stat(arg, &st) < 0)
        return 0;
    switch (op[1]) {
    case 'e': return 1;
    case 'f': return S_ISREG(st.st_mode);
    case 'd': return S_ISDIR(st.st_mode);
    case 'b': return S_ISBLK(st.st_mode);
    case 'c': return S_ISCHR(st.st_mode);
    case 'p': return S_ISFIFO(st.st_mode);
    case 'S': return S_ISSOCK(st.st_mode);
    case 's': return st.st_size > 0;
    case 'u': return (st.st_mode & S_ISUID) != 0;
    case 'g': return (st.st_mode & S_ISGID) != 0;
    case 'k': return (st.st_mode & S_ISVTX) != 0;
    }
    return 0;
}

static long long integer(struct test *t, const char *s)
{
    char *end;

    while (*s == ' ' || *s == '\t')
        s++;
    long long n = strtoll(s, &end, 10);

    while (*end == ' ' || *end == '\t')
        end++;
    if (end == s || *end) {
        if (t->error != 2)
            warn("%s: %s: not a whole number", t->name, s);
        t->error = 2;
    }
    return n;
}

static int binary(struct test *t, const char *a, const char *op, const char *b)
{
    if (op[0] != '-') {
        int order = strcmp(a, b);

        return op[0] == '=' ? order == 0 : op[0] == '!' ? order != 0 : op[0] == '<' ? order < 0 : order > 0;
    }
    if ((op[1] == 'n' && op[2] == 't') || op[1] == 'o' || (op[1] == 'e' && op[2] == 'f')) {
        struct stat x, y;
        int have_x = stat(a, &x) == 0, have_y = stat(b, &y) == 0;

        if (op[1] == 'e')
            return have_x && have_y && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
        if (op[1] == 'n')
            return have_x && (!have_y || x.st_mtime > y.st_mtime);
        return have_y && (!have_x || x.st_mtime < y.st_mtime);
    }
    long long x = integer(t, a), y = integer(t, b);

    if (strcmp(op, "-eq") == 0)
        return x == y;
    if (strcmp(op, "-ne") == 0)
        return x != y;
    if (strcmp(op, "-lt") == 0)
        return x < y;
    if (strcmp(op, "-le") == 0)
        return x <= y;
    if (strcmp(op, "-gt") == 0)
        return x > y;
    return x >= y;
}

static int primary(struct test *t)
{
    int left = t->count - t->at;
    char **a = t->args + t->at;

    if (left <= 0) {
        t->error = 1;
        return 0;
    }
    // an operator between two operands is tried first, so that operands which look like
    // operators themselves are still compared
    if (left >= 3 && is_binary(a[1])) {
        t->at += 3;
        return binary(t, a[0], a[1], a[2]);
    }
    if (left >= 2 && is_unary(a[0])) {
        t->at += 2;
        return unary(t, a[0], a[1]);
    }
    if (left >= 3 && strcmp(a[0], "(") == 0) {
        t->at++;
        int value = test_or(t);

        if (t->at >= t->count || strcmp(t->args[t->at], ")") != 0)
            t->error = 1;
        t->at++;
        return value;
    }
    t->at++;
    return *a[0] != 0;
}

static int test_not(struct test *t)
{
    int left = t->count - t->at;
    char **a = t->args + t->at;

    if (left >= 2 && strcmp(a[0], "!") == 0 && !(left >= 3 && is_binary(a[1]) && left != 4)) {
        t->at++;
        return !test_not(t);
    }
    return primary(t);
}

static int test_and(struct test *t)
{
    int value = test_not(t);

    while (!t->error && t->at < t->count && strcmp(t->args[t->at], "-a") == 0) {
        t->at++;
        int right = test_not(t);

        value = value && right;
    }
    return value;
}

static int test_or(struct test *t)
{
    int value = test_and(t);

    while (!t->error && t->at < t->count && strcmp(t->args[t->at], "-o") == 0) {
        t->at++;
        int right = test_and(t);

        value = value || right;
    }
    return value;
}

int builtin_test(int argc, char **argv)
{
    struct test t = { .name = argv[0], .args = argv + 1, .count = argc - 1 };

    if (strcmp(argv[0], "[") == 0) {
        if (argc < 2 || strcmp(argv[argc - 1], "]") != 0) {
            warn("[: the closing ] is missing");
            return 2;
        }
        t.count--;
    }
    if (t.count == 0)
        return 1;

    int value = test_or(&t);

    if (t.error || t.at != t.count) {
        if (t.error != 2)
            warn("%s: the condition cannot be understood", argv[0]);
        return 2;
    }
    return value ? 0 : 1;
}
