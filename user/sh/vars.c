// Shell variables. Each is kept as one "name=value" string, which is also the form in which
// the exported ones are handed to programs.

#include <stdlib.h>
#include <string.h>

#include "sh.h"

struct var {
    struct var *next;
    char *text;
    // how long the name is; the value follows the = after it
    size_t name_len;
    int flags;
};

#define BUCKETS 64

static struct var *table[BUCKETS];
static size_t count;

static unsigned hash(const char *name, size_t len)
{
    unsigned h = 5381;

    for (size_t i = 0; i < len; i++)
        h = h * 33 + (unsigned char)name[i];
    return h % BUCKETS;
}

static struct var **find(const char *name)
{
    size_t len = strlen(name);
    struct var **at = &table[hash(name, len)];

    for (; *at; at = &(*at)->next)
        if ((*at)->name_len == len && memcmp((*at)->text, name, len) == 0)
            break;
    return at;
}

const char *var_get(const char *name)
{
    struct var *v = *find(name);

    return v && !(v->flags & V_NOVALUE) ? v->text + v->name_len + 1 : NULL;
}

int var_flags(const char *name)
{
    struct var *v = *find(name);

    return v ? v->flags : 0;
}

int var_set(const char *name, const char *value, int flags)
{
    struct var **at = find(name), *v = *at;
    size_t name_len = strlen(name), value_len = strlen(value);

    if (v && (v->flags & V_READONLY)) {
        warn("%s: is read only", name);
        return -1;
    }
    char *text = xmalloc(name_len + value_len + 2);
    memcpy(text, name, name_len);
    text[name_len] = '=';
    memcpy(text + name_len + 1, value, value_len + 1);

    if (!v) {
        v = xmalloc(sizeof *v);
        v->next = NULL;
        v->name_len = name_len;
        v->flags = 0;
        *at = v;
        count++;
    } else {
        free(v->text);
    }
    v->text = text;
    v->flags = (v->flags & ~V_NOVALUE) | flags;
    return 0;
}

void var_add_flags(const char *name, int flags)
{
    struct var *v = *find(name);

    // a name that is exported before it has a value is exported once it gets one
    if (!v) {
        var_set(name, "", 0);
        v = *find(name);
        v->flags = V_NOVALUE;
    }
    v->flags |= flags;
}

int var_unset(const char *name)
{
    struct var **at = find(name), *v = *at;

    if (!v)
        return 0;
    if (v->flags & V_READONLY) {
        warn("%s: is read only", name);
        return -1;
    }
    *at = v->next;
    free(v->text);
    free(v);
    count--;
    return 0;
}

void var_restore(const char *name, const char *value, int flags)
{
    struct var **at = find(name), *v = *at;

    if (v) {
        *at = v->next;
        free(v->text);
        free(v);
        count--;
    }
    if (value)
        var_set(name, value, flags);
    else if (flags & V_NOVALUE)
        var_add_flags(name, flags);
}

void vars_import(char **env)
{
    for (; env && *env; env++) {
        const char *eq = strchr(*env, '=');

        if (!eq)
            continue;
        char *name = xstrndup(*env, (size_t)(eq - *env));

        if (is_name(name))
            var_set(name, eq + 1, V_EXPORT);
        free(name);
    }
}

char **vars_environ(void)
{
    char **env = xmalloc((count + 1) * sizeof *env);
    size_t n = 0;

    for (unsigned b = 0; b < BUCKETS; b++)
        for (struct var *v = table[b]; v; v = v->next)
            if ((v->flags & (V_EXPORT | V_NOVALUE)) == V_EXPORT)
                env[n++] = v->text;
    env[n] = NULL;
    return env;
}

static int by_name(const void *a, const void *b)
{
    const struct var *x = *(const struct var *const *)a, *y = *(const struct var *const *)b;
    size_t shorter = x->name_len < y->name_len ? x->name_len : y->name_len;
    int order = memcmp(x->text, y->text, shorter);

    return order ? order : (int)x->name_len - (int)y->name_len;
}

void vars_each(void (*fn)(const char *name, const char *value, int flags, void *arg), void *arg)
{
    struct var **all = xmalloc((count + 1) * sizeof *all);
    size_t n = 0;

    for (unsigned b = 0; b < BUCKETS; b++)
        for (struct var *v = table[b]; v; v = v->next)
            all[n++] = v;
    qsort(all, n, sizeof *all, by_name);
    for (size_t i = 0; i < n; i++) {
        char *name = xstrndup(all[i]->text, all[i]->name_len);

        fn(name, (all[i]->flags & V_NOVALUE) ? NULL : all[i]->text + all[i]->name_len + 1, all[i]->flags, arg);
        free(name);
    }
    free(all);
}
