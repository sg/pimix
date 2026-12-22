// Aliases: words that stand for other text when they begin a command. The text is put in place
// of the word as the command is read, so a new alias is used from the next command read on.

#include <stdlib.h>
#include <string.h>

#include "sh.h"

struct alias {
    struct alias *next;
    char *name;
    char *value;
};

static struct alias *aliases;

// Any word without quotes, expansions, slashes or the characters that end a word, and without
// an = that would make "alias name=value" ambiguous.
static int valid_name(const char *name, size_t n)
{
    if (n == 0)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (strchr(" \t\n|&;()<>'\"\\$`=/", name[i]) || (unsigned char)name[i] < ' ')
            return 0;
    return 1;
}

static struct alias **find(const char *name, size_t n)
{
    struct alias **at;

    for (at = &aliases; *at; at = &(*at)->next)
        if (strlen((*at)->name) == n && strncmp((*at)->name, name, n) == 0)
            break;
    return at;
}

const char *alias_get(const char *name)
{
    struct alias *a = *find(name, strlen(name));

    return a ? a->value : NULL;
}

static void set(const char *name, size_t n, const char *value)
{
    struct alias **at = find(name, n);

    if (*at) {
        free((*at)->value);
    } else {
        struct alias *a = xmalloc(sizeof *a);

        a->name = xstrndup(name, n);
        // kept in order so that they are listed in order
        for (at = &aliases; *at && strcmp((*at)->name, a->name) < 0; at = &(*at)->next)
            ;
        a->next = *at;
        *at = a;
    }
    (*at)->value = xstrdup(value);
}

static int unset(const char *name)
{
    struct alias **at = find(name, strlen(name)), *a = *at;

    if (!a)
        return -1;
    *at = a->next;
    free(a->name);
    free(a->value);
    free(a);
    return 0;
}

void aliases_each(void (*fn)(const char *name, void *arg), void *arg)
{
    for (struct alias *a = aliases; a; a = a->next)
        fn(a->name, arg);
}

static void put(struct buf *b, const struct alias *a)
{
    buf_printf(b, "alias %s=", a->name);
    quote(b, a->value);
    buf_putc(b, '\n');
}

void aliases_text(struct buf *out)
{
    for (struct alias *a = aliases; a; a = a->next)
        put(out, a);
}

static int flush(struct buf *b)
{
    int failed = b->len && write_all(1, b->s, b->len) < 0;

    if (failed)
        warn("alias: write error");
    buf_reset(b);
    return failed;
}

// alias: lists every alias, in a form that defines it again when run.
// alias name=value...: defines each; alias name...: lists those.
int b_alias(int argc, char **argv)
{
    struct buf b = { 0 };
    int status = 0;

    buf_reset(&b);
    if (argc == 1)
        aliases_text(&b);
    for (int i = 1; i < argc; i++) {
        const char *eq = strchr(argv[i], '=');
        size_t n = eq ? (size_t)(eq - argv[i]) : strlen(argv[i]);
        struct alias *a = *find(argv[i], n);

        if (eq && valid_name(argv[i], n)) {
            set(argv[i], n, eq + 1);
            continue;
        }
        // what was listed before a complaint is written before it
        status |= flush(&b);
        if (eq) {
            warn("alias: %.*s: not a name an alias can have", (int)n, argv[i]);
            status = 1;
        } else if (a) {
            put(&b, a);
        } else {
            warn("alias: %s: not found", argv[i]);
            status = 1;
        }
    }
    status |= flush(&b);
    buf_free(&b);
    return status;
}

// unalias name...: removes each; unalias -a: removes them all.
int b_unalias(int argc, char **argv)
{
    int status = 0;

    if (argc == 2 && strcmp(argv[1], "-a") == 0) {
        while (aliases)
            unset(aliases->name);
        return 0;
    }
    if (argc < 2) {
        warn("usage: unalias -a | name...");
        return 2;
    }
    for (int i = 1; i < argc; i++) {
        if (unset(argv[i]) < 0) {
            warn("unalias: %s: not found", argv[i]);
            status = 1;
        }
    }
    return status;
}
