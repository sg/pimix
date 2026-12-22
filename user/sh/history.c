// The lines typed at the line editor, kept in memory and in $HISTFILE ($HOME/.sh_history unless
// set otherwise). Each line is added to the end of the file as soon as it is typed, since a shell
// on the PicoCalc is usually ended by the power going off.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "edit.h"
#include "sh.h"

#define DEFAULT_SIZE 100

static char **lines;
static int count;
static int loaded;

// How many lines are kept: $HISTSIZE, or 100.
static int size_limit(void)
{
    const char *text = var_get("HISTSIZE");
    char *end;
    long n = text ? strtol(text, &end, 10) : DEFAULT_SIZE;

    if (!text || !*text || *end || n < 0)
        n = DEFAULT_SIZE;
    return n > 100000 ? 100000 : (int)n;
}

// $HISTFILE, or the default; NULL if it is set to nothing, which keeps the history in memory only.
static char *file_name(void)
{
    const char *set = var_get("HISTFILE"), *home;
    struct buf path = { 0 };

    if (set)
        return *set ? xstrdup(set) : NULL;
    home = var_get("HOME");
    if (!home || !*home)
        return NULL;
    buf_printf(&path, "%s/.sh_history", home);
    return path.s;
}

static void push(const char *line)
{
    int limit = size_limit();

    if (limit == 0)
        return;
    while (count >= limit) {
        free(lines[0]);
        memmove(lines, lines + 1, (size_t)--count * sizeof *lines);
    }
    lines = xrealloc(lines, ((size_t)count + 1) * sizeof *lines);
    lines[count++] = xstrdup(line);
}

static void forget_all(void)
{
    for (int i = 0; i < count; i++)
        free(lines[i]);
    free(lines);
    lines = NULL;
    count = 0;
}

// Writes the lines in memory over the file, by way of a new file so that one cut short by a
// loss of power leaves the old file whole.
static void rewrite(const char *path)
{
    struct buf tmp = { 0 }, text = { 0 };

    buf_printf(&tmp, "%s.new", path);
    for (int i = 0; i < count; i++) {
        buf_puts(&text, lines[i]);
        buf_putc(&text, '\n');
    }
    int fd = open(tmp.s, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

    if (fd >= 0) {
        int ok = write_all(fd, text.s ? text.s : "", text.len) == 0;

        if (close(fd) < 0 || !ok || rename(tmp.s, path) < 0)
            unlink(tmp.s);
    }
    buf_free(&tmp);
    buf_free(&text);
}

void history_load(void)
{
    if (loaded)
        return;
    loaded = 1;

    char *path = file_name();
    FILE *f = path ? fopen(path, "r") : NULL;

    if (!f) {
        free(path);
        return;
    }
    struct buf line = { 0 };
    int in_file = 0, c;

    while ((c = getc(f)) != EOF) {
        if (c != '\n') {
            buf_putc(&line, c);
            continue;
        }
        if (line.len) {
            push(line.s);
            in_file++;
        }
        buf_reset(&line);
    }
    fclose(f);
    buf_free(&line);
    // the file is cut down to what is kept only when it has grown well past that, so that it is
    // not written afresh each time a shell starts
    if (in_file > 2 * count && count > 0)
        rewrite(path);
    free(path);
}

int history_count(void)
{
    return count;
}

const char *history_get(int i)
{
    return i >= 0 && i < count ? lines[i] : NULL;
}

void history_add(const char *line)
{
    if (line[0] == ' ' || line[strspn(line, " \t")] == 0)
        return;
    if (count && strcmp(lines[count - 1], line) == 0)
        return;
    push(line);

    char *path = file_name();

    if (path && size_limit() > 0) {
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);

        if (fd >= 0) {
            struct buf text = { 0 };

            buf_printf(&text, "%s\n", line);
            write_all(fd, text.s, text.len);
            buf_free(&text);
            close(fd);
        }
    }
    free(path);
}

// history [N]: the lines, numbered from the oldest, or only the last N of them.
// history -c: forgets all of them, those in the file too.
int b_history(int argc, char **argv)
{
    int first = 0;

    history_load();
    if (argc == 2 && strcmp(argv[1], "-c") == 0) {
        char *path = file_name();

        forget_all();
        if (path && unlink(path) < 0 && errno != ENOENT) {
            warn("history: %s: %s", path, strerror(errno));
            free(path);
            return 1;
        }
        free(path);
        return 0;
    }
    if (argc == 2) {
        char *end;
        long n = strtol(argv[1], &end, 10);

        if (!*argv[1] || *end || n < 0) {
            warn("history: %s: not a count of lines", argv[1]);
            return 2;
        }
        first = n < count ? count - (int)n : 0;
    } else if (argc > 2) {
        warn("usage: history [-c | N]");
        return 2;
    }

    struct buf text = { 0 };

    for (int i = first; i < count; i++)
        buf_printf(&text, "%5d  %s\n", i + 1, lines[i]);
    int failed = text.len && write_all(1, text.s, text.len) < 0;

    if (failed)
        warn("history: %s", strerror(errno));
    buf_free(&text);
    return failed;
}
