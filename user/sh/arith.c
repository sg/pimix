// Arithmetic for $(( )): the integer expressions of C, on variables that hold numbers.

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sh.h"

struct arith {
    const char *at;
    const char *error;
    // how deep in the part of a ?: or && or || that is not taken, where nothing is assigned
    // and nothing divided
    int skip;
    int depth;
};

static long long ternary(struct arith *a);

static void skip_space(struct arith *a)
{
    while (isspace((unsigned char)*a->at))
        a->at++;
}

// Takes an operator if it comes next, and is not the start of a longer one.
static int op(struct arith *a, const char *text)
{
    size_t n = strlen(text);

    skip_space(a);
    if (strncmp(a->at, text, n) != 0)
        return 0;

    char next = a->at[n];
    if (n == 1 && next == '=' && strchr("<>!*/%+-&^|", text[0]))
        return 0;
    if (n == 1 && next == text[0] && strchr("<>&|+-=", text[0]))
        return 0;
    if (n == 2 && next == '=' && (strcmp(text, "<<") == 0 || strcmp(text, ">>") == 0))
        return 0;
    a->at += n;
    return 1;
}

static long long value_of(struct arith *a, const char *name)
{
    const char *text = var_get(name);
    long long value = 0;

    if (!text || !*text)
        return 0;
    // a variable may itself hold an expression
    if (a->depth > 20) {
        a->error = "expression nested too deeply";
        return 0;
    }
    struct arith inner = { .at = text, .depth = a->depth + 1 };

    value = ternary(&inner);
    skip_space(&inner);
    if (inner.error || *inner.at)
        a->error = inner.error ? inner.error : "a variable does not hold a number";
    return value;
}

static void assign(struct arith *a, const char *name, long long value)
{
    char text[32];

    if (a->skip || a->error)
        return;
    snprintf(text, sizeof text, "%lld", value);
    if (var_set(name, text, 0) < 0)
        a->error = "a variable could not be set";
}

static long long apply(struct arith *a, const char *o, long long x, long long y)
{
    unsigned long long ux = (unsigned long long)x, uy = (unsigned long long)y;

    switch (o[0]) {
    case '*': return (long long)(ux * uy);
    case '/':
    case '%':
        if (a->skip)
            return 0;
        if (y == 0) {
            a->error = "division by zero";
            return 0;
        }
        // the one division whose result does not fit
        if (y == -1)
            return o[0] == '/' ? (long long)(0 - ux) : 0;
        return o[0] == '/' ? x / y : x % y;
    case '+': return (long long)(ux + uy);
    case '-': return (long long)(ux - uy);
    case '<': return o[1] == '<' ? (long long)(ux << (uy & 63)) : 0;
    case '>': return o[1] == '>' ? x >> (uy & 63) : 0;
    case '&': return x & y;
    case '^': return x ^ y;
    case '|': return x | y;
    }
    return 0;
}

static long long primary(struct arith *a)
{
    skip_space(a);
    if (a->error)
        return 0;
    if (++a->depth > 200) {
        a->error = "expression nested too deeply";
        return 0;
    }

    long long value = 0;
    const char *at = a->at;

    if (*at == '(') {
        a->at++;
        value = ternary(a);
        skip_space(a);
        if (*a->at == ')')
            a->at++;
        else if (!a->error)
            a->error = "missing )";
    } else if (isdigit((unsigned char)*at)) {
        char *end;

        value = (long long)strtoull(at, &end, 0);
        if (isalnum((unsigned char)*end) || *end == '_')
            a->error = "not a number";
        a->at = end;
    } else if (isalpha((unsigned char)*at) || *at == '_') {
        char name[64];
        size_t n = 0;

        while (isalnum((unsigned char)at[n]) || at[n] == '_')
            n++;
        if (n >= sizeof name) {
            a->error = "name too long";
            a->depth--;
            return 0;
        }
        memcpy(name, at, n);
        name[n] = 0;
        a->at += n;

        static const char *const assigning[] = { "=", "*=", "/=", "%=", "+=", "-=", "<<=", ">>=", "&=", "^=", "|=" };
        skip_space(a);
        for (unsigned i = 0; i < sizeof assigning / sizeof assigning[0]; i++) {
            size_t len = strlen(assigning[i]);

            if (strncmp(a->at, assigning[i], len) != 0 || (i == 0 && a->at[1] == '='))
                continue;
            a->at += len;
            long long right = ternary(a);

            value = i == 0 ? right : apply(a, assigning[i], value_of(a, name), right);
            assign(a, name, value);
            a->depth--;
            return value;
        }
        value = value_of(a, name);
        if (strncmp(a->at, "++", 2) == 0 || strncmp(a->at, "--", 2) == 0) {
            assign(a, name, a->at[0] == '+' ? value + 1 : value - 1);
            a->at += 2;
        }
    } else if (!a->error) {
        a->error = *at ? "unexpected character" : "an operand is missing";
    }
    a->depth--;
    return value;
}

static long long unary(struct arith *a)
{
    skip_space(a);
    if (a->error)
        return 0;
    // ++name and --name
    if ((a->at[0] == '+' || a->at[0] == '-') && a->at[1] == a->at[0]) {
        const char *save = a->at;
        char sign = a->at[0], name[64];
        size_t n = 0;

        a->at += 2;
        skip_space(a);
        while (isalnum((unsigned char)a->at[n]) || a->at[n] == '_')
            n++;
        if (n && n < sizeof name && !isdigit((unsigned char)a->at[0])) {
            memcpy(name, a->at, n);
            name[n] = 0;
            a->at += n;
            long long value = value_of(a, name) + (sign == '+' ? 1 : -1);

            assign(a, name, value);
            return value;
        }
        a->at = save;
    }
    if (*a->at == '+' || *a->at == '-' || *a->at == '!' || *a->at == '~') {
        char o = *a->at++;
        long long value = unary(a);

        return o == '-' ? (long long)(0 - (unsigned long long)value) : o == '!' ? !value : o == '~' ? ~value : value;
    }
    return primary(a);
}

// The operators with two operands, least binding first; each level's are tried in order,
// so one that begins another of its level comes after it.
static const char *const levels[][5] = {
    { "|", NULL }, { "^", NULL }, { "&", NULL }, { "==", "!=", NULL }, { "<=", ">=", "<", ">", NULL },
    { "<<", ">>", NULL }, { "+", "-", NULL }, { "*", "/", "%", NULL },
};
#define LEVELS (sizeof levels / sizeof levels[0])

static long long binary(struct arith *a, unsigned level)
{
    if (level == LEVELS)
        return unary(a);

    long long left = binary(a, level + 1);
    for (;;) {
        const char *found = NULL;

        for (unsigned i = 0; levels[level][i] && !found; i++)
            if (op(a, levels[level][i]))
                found = levels[level][i];
        if (!found || a->error)
            return left;

        long long right = binary(a, level + 1);
        if (strcmp(found, "==") == 0)
            left = left == right;
        else if (strcmp(found, "!=") == 0)
            left = left != right;
        else if (strcmp(found, "<=") == 0)
            left = left <= right;
        else if (strcmp(found, ">=") == 0)
            left = left >= right;
        else if (strcmp(found, "<") == 0)
            left = left < right;
        else if (strcmp(found, ">") == 0)
            left = left > right;
        else
            left = apply(a, found, left, right);
    }
}

static long long logical_and(struct arith *a)
{
    long long left = binary(a, 0);

    while (!a->error && op(a, "&&")) {
        a->skip += !left;
        long long right = binary(a, 0);
        a->skip -= !left;
        left = left && right;
    }
    return left;
}

static long long logical_or(struct arith *a)
{
    long long left = logical_and(a);

    while (!a->error && op(a, "||")) {
        a->skip += !!left;
        long long right = logical_and(a);
        a->skip -= !!left;
        left = left || right;
    }
    return left;
}

static long long ternary(struct arith *a)
{
    long long condition = logical_or(a);

    skip_space(a);
    if (a->error || *a->at != '?')
        return condition;
    a->at++;
    a->skip += !condition;
    long long yes = ternary(a);
    a->skip -= !condition;
    skip_space(a);
    if (*a->at != ':') {
        if (!a->error)
            a->error = "a ? with no :";
        return 0;
    }
    a->at++;
    a->skip += !!condition;
    long long no = ternary(a);
    a->skip -= !!condition;
    return condition ? yes : no;
}

int arith(const char *expression, long long *result)
{
    struct arith a = { .at = expression };

    skip_space(&a);
    // nothing at all is zero
    *result = *a.at ? ternary(&a) : 0;
    skip_space(&a);
    if (!a.error && *a.at)
        a.error = "unexpected character";
    if (a.error) {
        warn("arithmetic: %s in \"%s\"", a.error, expression);
        return -1;
    }
    return 0;
}
