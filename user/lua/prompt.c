// Lua's prompt, which uses the shell's line editor and history. The functions that those two call
// in the shell are here in a form that suits Lua.

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lauxlib.h"
#include "lua.h"

#include "../sh/edit.h"
#include "../sh/input.h"

struct shell sh = { .name = "lua", .interactive = 1, .opt_emacs = 1 };

static lua_State *state;
// more names than this are not looked at
#define MOST_NAMES 1000

const char *var_get(const char *name)
{
    static char *path;
    const char *home;

    if (strcmp(name, "HISTFILE") != 0)
        return strcmp(name, "TERM") == 0 || strcmp(name, "HOME") == 0 ? getenv(name) : NULL;
    if (!path && (home = getenv("HOME")) && *home) {
        struct buf made = { 0 };

        buf_printf(&made, "%s/.lua_history", home);
        path = made.s;
    }
    return path ? path : "";
}

void traps_run(void)
{
}

ssize_t read_typed(int fd, void *buf, size_t n)
{
    if (sh.interrupted) {
        errno = EINTR;
        return -1;
    }
    return read(fd, buf, n);
}

static void on_interrupt(int sig)
{
    (void)sig;
    sh.interrupted = 1;
}

void prompt_start(lua_State *L)
{
    state = L;
}

char *prompt_read(char *buffer, const char *prompt)
{
    static struct buf line;
    struct sigaction interrupt = { .sa_handler = on_interrupt }, before;
    int got, err;

    fflush(stdout);
    if (!edit_usable(0)) {
        fputs(prompt, stdout);
        fflush(stdout);
        return fgets(buffer, LUA_MAXINPUT, stdin);
    }
    buf_reset(&line);
    sh.interrupted = 0;
    // without SA_RESTART, so that the key ends the read
    sigaction(SIGINT, &interrupt, &before);
    got = edit_line(0, prompt, &line);
    err = errno;
    sigaction(SIGINT, &before, NULL);
    if (got == 1)
        return line.s;
    if (got == -1 && err == EINTR) {
        write_all(2, "\n", 1);
        // a statement that is on several lines has no other way to be given up
        strcpy(buffer, strcmp(prompt, LUA_PROMPT2) == 0 ? "\003" : "");
        return buffer;
    }
    return NULL;
}

void prompt_keep(const char *line)
{
    struct buf kept = { 0 };
    char *next, *end;
    // The history has a line for each entry, so a statement on several lines becomes one, unless
    // it may have a remark, which would then take in all that follows it.
    int join = !strstr(line, "--");

    if (!edit_usable(0) || strchr(line, '\003'))
        return;
    buf_puts(&kept, line);
    for (next = kept.s; (end = strchr(next, '\n')); next = end + 1) {
        *end = join ? ' ' : 0;
        if (!join)
            history_add(next);
    }
    history_add(join ? kept.s : next);
    buf_free(&kept);
}

// ---- Tab

static int in_name(int c)
{
    return c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int compare(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

// Takes the value at the top of the stack to the table where its fields are looked up: itself, or
// the __index of its metatable. Nothing here calls a metamethod, as Tab should have no effects.
static int to_table(lua_State *L)
{
    if (lua_istable(L, -1))
        return 1;
    if (!luaL_getmetafield(L, -1, "__index"))
        return 0;
    lua_remove(L, -2);
    return lua_istable(L, -1);
}

// Looks up the names before the one that is being typed, from the first to the last.
static int find_table(lua_State *L, const char *s, const char *end)
{
    lua_pushglobaltable(L);
    while (s < end) {
        const char *name = s;

        while (s < end && in_name((unsigned char)*s))
            s++;
        if (s == name || !to_table(L))
            return 0;
        lua_pushlstring(L, name, (size_t)(s - name));
        lua_rawget(L, -2);
        lua_remove(L, -2);
        s++;
    }
    return to_table(L);
}

void completion_find(const char *line, size_t pos, struct completion *c)
{
    static const char *const words[] = { "and", "break", "do", "else", "elseif", "end", "false", "for", "function",
        "global", "goto", "if", "in", "local", "nil", "not", "or", "repeat", "return", "then", "true", "until", "while" };
    lua_State *L = state;
    size_t first = pos, start = pos, n;
    int top = lua_gettop(L);

    memset(c, 0, sizeof *c);
    while (start > 0 && in_name((unsigned char)line[start - 1]))
        start--;
    first = start;
    while (first > 0 && (in_name((unsigned char)line[first - 1]) || line[first - 1] == '.' || line[first - 1] == ':'))
        first--;
    c->start = start;
    n = pos - start;
    // everything there is would be too much to list
    if (first == pos)
        return;
    c->names = xmalloc((MOST_NAMES + sizeof words / sizeof *words) * sizeof *c->names);
    if (first == start)
        for (size_t i = 0; i < sizeof words / sizeof *words; i++)
            if (strncmp(words[i], line + start, n) == 0)
                c->names[c->count++] = xstrdup(words[i]);
    if (lua_checkstack(L, 8) && find_table(L, line + first, line + start)) {
        lua_pushnil(L);
        while (c->count < MOST_NAMES && lua_next(L, -2)) {
            const char *name = lua_type(L, -2) == LUA_TSTRING ? lua_tostring(L, -2) : "";

            if (*name && !(name[0] >= '0' && name[0] <= '9') && strncmp(name, line + start, n) == 0) {
                size_t good = 0;

                while (in_name((unsigned char)name[good]))
                    good++;
                if (!name[good])
                    c->names[c->count++] = xstrdup(name);
            }
            lua_pop(L, 1);
        }
    }
    lua_settop(L, top);
    qsort(c->names, c->count, sizeof *c->names, compare);
}

void completion_free(struct completion *c)
{
    for (size_t i = 0; i < c->count; i++)
        free(c->names[i]);
    free(c->names);
    c->names = NULL;
    c->count = 0;
}

void completion_text(const struct completion *c, struct buf *out)
{
    size_t same = strlen(c->names[0]);

    for (size_t i = 1; i < c->count; i++) {
        size_t n = 0;

        while (n < same && c->names[i][n] == c->names[0][n])
            n++;
        same = n;
    }
    buf_put(out, c->names[0], same);
}
