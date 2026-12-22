#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sh.h"

void warn(const char *format, ...)
{
    struct buf b = { 0 };
    char text[512];
    va_list ap;

    va_start(ap, format);
    vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    // one write, so that messages from several processes do not run into each other
    buf_printf(&b, "%s: ", sh.name ? sh.name : "sh");
    if (!sh.interactive && sh.line)
        buf_printf(&b, "line %d: ", sh.line);
    buf_puts(&b, text);
    buf_putc(&b, '\n');
    write_all(2, b.s, b.len);
    buf_free(&b);
}

void fatal(const char *format, ...)
{
    char text[512];
    va_list ap;

    va_start(ap, format);
    vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    warn("%s", text);
    exit(2);
}

int write_all(int fd, const char *s, size_t n)
{
    while (n) {
        ssize_t put = write(fd, s, n);

        if (put < 0 && errno == EINTR)
            continue;
        if (put <= 0)
            return -1;
        s += put;
        n -= (size_t)put;
    }
    return 0;
}

void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);

    if (!p)
        fatal("out of memory");
    return p;
}

void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p)
        fatal("out of memory");
    return p;
}

char *xstrndup(const char *s, size_t n)
{
    char *copy = xmalloc(n + 1);

    memcpy(copy, s, n);
    copy[n] = 0;
    return copy;
}

char *xstrdup(const char *s)
{
    return xstrndup(s, strlen(s));
}

void buf_room(struct buf *b, size_t more)
{
    if (b->len + more + 1 > b->cap) {
        size_t need = b->len + more + 1;

        // by a quarter, as the old and the new are both held while one is copied to the other
        b->cap = need + need / 4 + 16;
        b->s = xrealloc(b->s, b->cap);
    }
}

void buf_putc(struct buf *b, int c)
{
    buf_room(b, 1);
    b->s[b->len++] = (char)c;
    b->s[b->len] = 0;
}

void buf_put(struct buf *b, const char *s, size_t n)
{
    buf_room(b, n);
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

void buf_puts(struct buf *b, const char *s)
{
    buf_put(b, s, strlen(s));
}

void buf_printf(struct buf *b, const char *format, ...)
{
    va_list ap;

    va_start(ap, format);
    int n = vsnprintf(NULL, 0, format, ap);
    va_end(ap);
    if (n < 0)
        return;
    buf_room(b, (size_t)n);
    va_start(ap, format);
    vsnprintf(b->s + b->len, (size_t)n + 1, format, ap);
    va_end(ap);
    b->len += (size_t)n;
}

void buf_reset(struct buf *b)
{
    buf_room(b, 0);
    b->len = 0;
    b->s[0] = 0;
}

void buf_free(struct buf *b)
{
    free(b->s);
    b->s = NULL;
    b->len = b->cap = 0;
}

struct chunk {
    struct chunk *next;
    size_t used;
    size_t size;
    char data[];
};

struct arena {
    struct chunk *chunks;
};

// the first is small, since each function defined has an arena of its own and most are short
#define CHUNK_FIRST 240
#define CHUNK_MOST  2000

struct arena *arena_new(void)
{
    struct arena *a = xmalloc(sizeof *a);

    a->chunks = NULL;
    return a;
}

void arena_free(struct arena *a)
{
    if (!a)
        return;
    while (a->chunks) {
        struct chunk *next = a->chunks->next;

        free(a->chunks);
        a->chunks = next;
    }
    free(a);
}

void *arena_alloc(struct arena *a, size_t n)
{
    n = (n + 7) & ~(size_t)7;
    if (!a->chunks || a->chunks->used + n > a->chunks->size) {
        size_t size = a->chunks ? a->chunks->size * 2 : CHUNK_FIRST;

        if (size > CHUNK_MOST)
            size = CHUNK_MOST;
        if (size < n)
            size = n;
        struct chunk *c = xmalloc(sizeof *c + size);

        c->next = a->chunks;
        c->used = 0;
        c->size = size;
        a->chunks = c;
    }
    void *p = a->chunks->data + a->chunks->used;

    a->chunks->used += n;
    memset(p, 0, n);
    return p;
}

char *arena_strdup(struct arena *a, const char *s)
{
    size_t n = strlen(s) + 1;
    char *copy = arena_alloc(a, n);

    memcpy(copy, s, n);
    return copy;
}

void quote(struct buf *b, const char *s)
{
    buf_putc(b, '\'');
    for (; *s; s++) {
        if (*s == '\'')
            buf_puts(b, "'\\''");
        else
            buf_putc(b, *s);
    }
    buf_putc(b, '\'');
}

void free_argv(char **argv)
{
    for (char **p = argv; p && *p; p++)
        free(*p);
    free(argv);
}

int is_name(const char *s)
{
    if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '_'))
        return 0;
    for (s++; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '_' || (*s >= '0' && *s <= '9')))
            return 0;
    return 1;
}
