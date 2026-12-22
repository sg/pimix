// Tab completion, as bash does it without completion rules of its own: the first word of a
// command is completed from the shell's builtins and functions, its reserved words and the
// programs on the PATH; a word that begins with $ from the variables, one that begins with ~
// from the users; any other word from the names of files.

#include <dirent.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "edit.h"
#include "sh.h"

static const char *const reserved[] = {
    "!", "case", "do", "done", "elif", "else", "esac", "fi", "for", "if", "in", "then", "until", "while", "{", "}",
};

// The words after which another command begins.
static const char *const leading[] = { "!", "do", "elif", "else", "if", "then", "until", "while", "{" };

struct found {
    char **names;
    size_t count, cap;
    const char *prefix;
    size_t prefix_len;
};

static int starts_with(const char *name, const struct found *f)
{
    return strncmp(name, f->prefix, f->prefix_len) == 0;
}

static void add(struct found *f, const char *name, int dir)
{
    if (f->count == f->cap) {
        f->cap = f->cap ? f->cap * 2 : 32;
        f->names = xrealloc(f->names, f->cap * sizeof *f->names);
    }
    struct buf b = { 0 };

    buf_puts(&b, name);
    if (dir)
        buf_putc(&b, '/');
    f->names[f->count++] = b.s;
}

static void add_variable(const char *name, const char *value, int flags, void *arg)
{
    (void)value;
    (void)flags;
    if (starts_with(name, arg))
        add(arg, name, 0);
}

static void add_function(const char *name, void *arg)
{
    if (starts_with(name, arg))
        add(arg, name, 0);
}

// The directory that a path's leading ~ or ~user stands for, followed by the rest of it.
static char *tilde(const char *path)
{
    struct buf b = { 0 };

    if (path[0] != '~')
        return xstrdup(path);
    size_t n = strcspn(path, "/");
    const char *home = NULL;

    if (n == 1) {
        home = var_get("HOME");
    } else {
        char *user = xstrndup(path + 1, n - 1);
        const struct passwd *pw = getpwnam(user);

        free(user);
        if (pw)
            home = pw->pw_dir;
    }
    if (!home)
        return xstrdup(path);
    buf_puts(&b, home);
    buf_puts(&b, path + n);
    return b.s;
}

// The names in a directory that begin with the prefix; hidden ones only for a prefix that begins
// with a dot. With programs set, only directories and files that can be run.
static void add_files(struct found *f, const char *dir, int programs)
{
    char *opened = tilde(*dir ? dir : ".");
    DIR *d = opendir(opened);
    struct dirent *ent;

    if (!d) {
        free(opened);
        return;
    }
    while ((ent = readdir(d))) {
        const char *name = ent->d_name;
        struct stat st;

        if (!starts_with(name, f) || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        if (name[0] == '.' && f->prefix[0] != '.')
            continue;

        struct buf path = { 0 };
        size_t n = strlen(opened);

        buf_printf(&path, "%s%s%s", opened, n && opened[n - 1] == '/' ? "" : "/", name);
        int is_dir = stat(path.s, &st) == 0 && S_ISDIR(st.st_mode);

        if (!programs || is_dir || (S_ISREG(st.st_mode) && access(path.s, X_OK) == 0))
            add(f, name, is_dir);
        buf_free(&path);
    }
    closedir(d);
    free(opened);
}

static void add_programs(struct found *f)
{
    const char *path = var_get("PATH");

    for (unsigned i = 0; builtin_name(i); i++)
        if (starts_with(builtin_name(i), f))
            add(f, builtin_name(i), 0);
    functions_each(add_function, f);
    aliases_each(add_function, f);
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++)
        if (starts_with(reserved[i], f))
            add(f, reserved[i], 0);
    while (path && *path) {
        size_t n = strcspn(path, ":");
        char *dir = xstrndup(path, n);
        DIR *d = opendir(*dir ? dir : ".");
        struct dirent *ent;

        while (d && (ent = readdir(d))) {
            struct buf full = { 0 };
            struct stat st;

            if (!starts_with(ent->d_name, f) || ent->d_name[0] == '.')
                continue;
            buf_printf(&full, "%s/%s", *dir ? dir : ".", ent->d_name);
            if (stat(full.s, &st) == 0 && S_ISREG(st.st_mode) && access(full.s, X_OK) == 0)
                add(f, ent->d_name, 0);
            buf_free(&full);
        }
        if (d)
            closedir(d);
        free(dir);
        path += n;
        if (*path)
            path++;
    }
}

static void add_users(struct found *f)
{
    FILE *in = fopen("/etc/passwd", "r");
    char line[256];

    while (in && fgets(line, sizeof line, in)) {
        line[strcspn(line, ":\n")] = 0;
        if (line[0] && starts_with(line, f))
            add(f, line, 1);
    }
    if (in)
        fclose(in);
}

static int compare(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static int is_name_char(int c)
{
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static int is_leading(const char *word, size_t n)
{
    for (size_t i = 0; i < sizeof leading / sizeof leading[0]; i++)
        if (strlen(leading[i]) == n && strncmp(leading[i], word, n) == 0)
            return 1;
    return 0;
}

// What is known of the word that ends at the cursor.
struct typed_word {
    size_t start;
    // the word as the shell will take it, without its quotes, and where each of its characters
    // came from in the line
    struct buf text;
    size_t *from;
    char quote;
    size_t quote_at;
    int command;
};

// Goes through the line as far as the cursor, keeping track of quotes, to find where the word
// being typed begins and whether it is the first word of a command.
static void find_word(const char *line, size_t pos, struct typed_word *w)
{
    int command = 1, in_word = 0, after_redirect = 0;
    size_t start = pos;

    w->quote = 0;
    for (size_t i = 0; i < pos; i++) {
        char c = line[i];

        if (w->quote == '\'') {
            if (c == '\'')
                w->quote = 0;
            continue;
        }
        if (w->quote == '"') {
            if (c == '\\' && i + 1 < pos)
                i++;
            else if (c == '"')
                w->quote = 0;
            continue;
        }
        if (c == ' ' || c == '\t' || strchr(";&|()<>`", c)) {
            if (in_word) {
                const char *word = line + start;
                size_t n = i - start;
                int assignment = memchr(word, '=', n) && is_name_char((unsigned char)word[0]) && word[0] != '=';

                // a word that sets a variable, a reserved word like "then" and a redirection's file
                // leave the next word the first of a command if this one was
                if (!(command && (assignment || is_leading(word, n))) && !after_redirect)
                    command = 0;
                after_redirect = 0;
                in_word = 0;
            }
            if (c == '<' || c == '>')
                after_redirect = 1;
            else if (c != ' ' && c != '\t' && c != ')')
                command = 1;
            else if (c == ')')
                command = 0;
            continue;
        }
        if (!in_word) {
            in_word = 1;
            start = i;
        }
        if (c == '\\' && i + 1 < pos) {
            i++;
        } else if (c == '\'' || c == '"') {
            w->quote = c;
            w->quote_at = i;
        }
    }
    if (!in_word)
        start = pos;
    w->start = start;
    w->command = command && !after_redirect;

    // the word as the shell will see it
    char quote = 0;

    w->from = xmalloc((pos - start + 1) * sizeof *w->from);
    memset(&w->text, 0, sizeof w->text);
    buf_puts(&w->text, "");
    for (size_t i = start; i < pos; i++) {
        char c = line[i];

        if (quote == '\'' ? c == '\'' : quote == '"' ? c == '"' : (c == '\'' || c == '"')) {
            quote = quote ? 0 : c;
            continue;
        }
        size_t at = i;

        if (c == '\\' && quote != '\'' && i + 1 < pos && (quote == 0 || strchr("\\\"$`", line[i + 1])))
            c = line[++i];
        w->from[w->text.len] = at;
        buf_putc(&w->text, c);
    }
}

void completion_find(const char *line, size_t pos, struct completion *c)
{
    struct typed_word w;
    struct found f = { 0 };

    memset(c, 0, sizeof *c);
    find_word(line, pos, &w);
    c->quote = w.quote;
    c->space_after = 1;

    // a variable's name after an unquoted or double-quoted $
    size_t name = pos;

    while (name > w.start && is_name_char((unsigned char)line[name - 1]))
        name--;
    if (name > 0 && line[name - 1] == '$' && w.quote != '\'' && (name < 2 || line[name - 2] != '\\') &&
        (name == pos || !(line[name] >= '0' && line[name] <= '9'))) {
        char *prefix = xstrndup(line + name, pos - name);

        f.prefix = prefix;
        f.prefix_len = strlen(prefix);
        vars_each(add_variable, &f);
        c->start = name;
        c->space_after = w.quote == 0;
        free(prefix);
    } else {
        const char *text = w.text.s;
        char *slash = strrchr(text, '/');
        size_t part = slash ? (size_t)(slash - text) + 1 : 0;

        c->start = part < w.text.len ? w.from[part] : pos;
        f.prefix = text + part;
        f.prefix_len = strlen(f.prefix);
        if (text[0] == '~' && !slash) {
            f.prefix = text + 1;
            f.prefix_len--;
            c->start = w.text.len > 1 ? w.from[1] : pos;
            add_users(&f);
        } else if (w.command && !slash) {
            add_programs(&f);
        } else {
            char *dir = xstrndup(text, part);

            add_files(&f, dir, w.command);
            free(dir);
        }
    }
    c->quote_in_part = c->quote && w.quote_at >= c->start;
    free(w.from);
    buf_free(&w.text);

    if (f.count)
        qsort(f.names, f.count, sizeof *f.names, compare);
    size_t kept = 0;

    for (size_t i = 0; i < f.count; i++) {
        if (kept && strcmp(f.names[kept - 1], f.names[i]) == 0)
            free(f.names[i]);
        else
            f.names[kept++] = f.names[i];
    }
    c->names = f.names;
    c->count = kept;
}

void completion_free(struct completion *c)
{
    for (size_t i = 0; i < c->count; i++)
        free(c->names[i]);
    free(c->names);
    c->names = NULL;
    c->count = 0;
}

// Adds a name as it has to be written where it goes: with a backslash before each character the
// shell would otherwise take for something else, or inside the quote that is open there.
static void quote_name(struct buf *out, const char *name, size_t n, char quote)
{
    for (size_t i = 0; i < n; i++) {
        char c = name[i];

        if (quote == '"' ? strchr("\"\\$`", c) != NULL
                         : !quote && (strchr(" \t\n\\'\"$`|&;()<>*?[]{}!", c) || (i == 0 && strchr("~#", c))))
            buf_putc(out, '\\');
        buf_putc(out, c);
    }
}

void completion_text(const struct completion *c, struct buf *out)
{
    size_t n = c->count ? strlen(c->names[0]) : 0;

    for (size_t i = 1; i < c->count; i++) {
        size_t same = 0;

        while (same < n && c->names[i][same] == c->names[0][same])
            same++;
        n = same;
    }
    if (c->quote_in_part)
        buf_putc(out, c->quote);
    quote_name(out, c->count ? c->names[0] : "", n, c->quote);
    if (c->count == 1 && n && c->names[0][n - 1] != '/' && c->space_after) {
        // a quote is closed after a name that is complete, so that the space ends the word
        if (c->quote)
            buf_putc(out, c->quote);
        buf_putc(out, ' ');
    }
}
