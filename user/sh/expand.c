// Word expansion: from a word as it was written to the arguments it stands for.

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sh.h"

// What each character of a word being expanded is, which decides what may still be done
// with it.
enum {
    C_LITERAL, // written in the word outside quotes: may match file names, is never split
    C_QUOTED,  // from within quotes: stands for itself
    C_RESULT,  // from an expansion outside quotes: split into fields, and may match file names
    C_BREAK,   // not a character: a field ends here, as between the parts of "$@"
    C_EXISTS,  // not a character: there is a field here even if it has nothing in it, as ""
};

struct expansion {
    struct buf chars;
    struct buf kinds;
};

#define X_TILDE   1
// in a here-document only $, ` and \ are special
#define X_HEREDOC 2

static int expand_into(struct expansion *e, const char *text, int flags, int in_double);

static void add(struct expansion *e, int c, int kind)
{
    buf_putc(&e->chars, c);
    buf_putc(&e->kinds, kind);
}

static void add_string(struct expansion *e, const char *s, int kind)
{
    size_t n = strlen(s);

    // all at once, as two that grow by turns are each moved every time
    buf_room(&e->chars, n);
    buf_room(&e->kinds, n);
    for (; *s; s++)
        add(e, (unsigned char)*s, kind);
}

static void expansion_free(struct expansion *e)
{
    buf_free(&e->chars);
    buf_free(&e->kinds);
}

// ---- finding where the parts of a word end

static size_t skip_dollar(const char *s, size_t i);

static size_t skip_single(const char *s, size_t i)
{
    while (s[i] && s[i] != '\'')
        i++;
    return s[i] ? i + 1 : i;
}

static size_t skip_backtick(const char *s, size_t i)
{
    for (; s[i] && s[i] != '`'; i++)
        if (s[i] == '\\' && s[i + 1])
            i++;
    return s[i] ? i + 1 : i;
}

static size_t skip_double(const char *s, size_t i)
{
    while (s[i] && s[i] != '"') {
        if (s[i] == '\\' && s[i + 1])
            i += 2;
        else if (s[i] == '$')
            i = skip_dollar(s, i);
        else if (s[i] == '`')
            i = skip_backtick(s, i + 1);
        else
            i++;
    }
    return s[i] ? i + 1 : i;
}

// The index of the } that ends a ${, given the index after the {.
static size_t brace_end(const char *s, size_t i, int in_double)
{
    while (s[i] && s[i] != '}') {
        if (s[i] == '\\' && s[i + 1])
            i += 2;
        else if (s[i] == '\'' && !in_double)
            i = skip_single(s, i + 1);
        else if (s[i] == '"')
            i = skip_double(s, i + 1);
        else if (s[i] == '`')
            i = skip_backtick(s, i + 1);
        else if (s[i] == '$')
            i = skip_dollar(s, i);
        else
            i++;
    }
    return i;
}

// The index of the first of the two ) that end a $((, given the index after the second (.
static size_t arith_end(const char *s, size_t i)
{
    int depth = 0;

    for (; s[i]; i++) {
        if (s[i] == '(') {
            depth++;
        } else if (s[i] == ')') {
            if (depth == 0)
                break;
            depth--;
        }
    }
    return i;
}

// The index after whatever a $ at s[i] introduces.
static size_t skip_dollar(const char *s, size_t i)
{
    if (s[i + 1] == '{') {
        size_t end = brace_end(s, i + 2, 0);

        return s[end] ? end + 1 : end;
    }
    if (s[i + 1] == '(' && s[i + 2] == '(') {
        size_t end = arith_end(s, i + 3);

        return s[end] && s[end + 1] ? end + 2 : strlen(s);
    }
    if (s[i + 1] == '(') {
        long length = command_extent(s + i + 2);

        return length < 0 ? strlen(s) : i + 2 + (size_t)length + 1;
    }
    return i + 1;
}

// ---- parameters

static int is_special(int c)
{
    return c == '@' || c == '*' || c == '#' || c == '?' || c == '-' || c == '$' || c == '!';
}

// The value of a parameter other than @ and *, or NULL if it is not set. What is returned
// may be in number, which the caller provides.
static const char *param_value(const char *name, char number[24])
{
    if (isdigit((unsigned char)name[0])) {
        long n = strtol(name, NULL, 10);

        if (n == 0)
            return sh.name;
        return n <= sh.nparams ? sh.params[n - 1] : NULL;
    }
    if (!name[1]) {
        switch (name[0]) {
        case '#':
            snprintf(number, 24, "%d", sh.nparams);
            return number;
        case '?':
            snprintf(number, 24, "%d", sh.status);
            return number;
        case '$':
            snprintf(number, 24, "%d", (int)sh.pid);
            return number;
        case '!':
            if (!sh.last_bg)
                return NULL;
            snprintf(number, 24, "%d", (int)sh.last_bg);
            return number;
        case '-':
            snprintf(number, 24, "%s%s%s%s%s", sh.opt_errexit ? "e" : "", sh.opt_noglob ? "f" : "",
                     sh.interactive ? "i" : "", sh.opt_nounset ? "u" : "", sh.opt_xtrace ? "x" : "");
            return number;
        }
    }
    return var_get(name);
}

// What separates the positional parameters when "$*" joins them: the first character of
// IFS, a space if IFS is not set, nothing if it is empty.
static int join_char(void)
{
    const char *ifs = var_get("IFS");

    return ifs ? (unsigned char)ifs[0] : ' ';
}

static char *joined_params(void)
{
    struct buf b = { 0 };
    int sep = join_char();

    buf_reset(&b);
    for (int i = 0; i < sh.nparams; i++) {
        if (i && sep)
            buf_putc(&b, sep);
        buf_puts(&b, sh.params[i]);
    }
    return b.s;
}

// $@ and $*: each parameter a field of its own, except that "$*" is all of them as one.
static void add_params(struct expansion *e, int star, int in_double)
{
    if (star && in_double) {
        char *all = joined_params();

        add_string(e, all, C_QUOTED);
        free(all);
        return;
    }
    for (int i = 0; i < sh.nparams; i++) {
        if (i)
            add(e, 0, C_BREAK);
        if (in_double)
            add(e, 0, C_EXISTS);
        add_string(e, sh.params[i], in_double ? C_QUOTED : C_RESULT);
    }
}

// Removes from value the shortest or longest part at its start or end that matches pattern.
static char *trim(const char *value, const char *pattern, int at_end, int longest)
{
    size_t len = strlen(value);
    char *copy = xstrdup(value);

    if (at_end) {
        for (size_t n = 0; n <= len; n++) {
            size_t i = longest ? n : len - n;

            if (fnmatch(pattern, value + i, 0) == 0) {
                copy[i] = 0;
                break;
            }
        }
    } else {
        for (size_t n = 0; n <= len; n++) {
            size_t i = longest ? len - n : n;
            char saved = copy[i];

            copy[i] = 0;
            int matched = fnmatch(pattern, copy, 0) == 0;
            copy[i] = saved;
            if (matched) {
                memmove(copy, copy + i, len - i + 1);
                break;
            }
        }
    }
    return copy;
}

// Expands what is between ${ and }.
static int expand_braces(struct expansion *e, const char *inside, int in_double)
{
    int kind = in_double ? C_QUOTED : C_RESULT;
    char number[24], name[64];
    size_t n = 0;

    // ${#name}, the length of a value; but ${#} and ${#-word} are about the parameter #
    if (inside[0] == '#' && inside[1] && !(strchr("-=?+:%", inside[1]) && !(inside[1] == '-' && !inside[2]))) {
        const char *of = inside + 1;

        if (strcmp(of, "@") == 0 || strcmp(of, "*") == 0) {
            snprintf(number, sizeof number, "%d", sh.nparams);
        } else {
            const char *value = param_value(of, number);

            if (!value && sh.opt_nounset) {
                warn("%s: parameter not set", of);
                sh.fatal = 1;
                return -1;
            }
            snprintf(number, sizeof number, "%u", (unsigned)strlen(value ? value : ""));
        }
        add_string(e, number, kind);
        return 0;
    }

    if (isalpha((unsigned char)inside[0]) || inside[0] == '_') {
        while (isalnum((unsigned char)inside[n]) || inside[n] == '_')
            n++;
    } else if (isdigit((unsigned char)inside[0])) {
        while (isdigit((unsigned char)inside[n]))
            n++;
    } else if (is_special((unsigned char)inside[0])) {
        n = 1;
    }
    if (n == 0 || n >= sizeof name) {
        warn("${%s}: bad substitution", inside);
        sh.fatal = 1;
        return -1;
    }
    memcpy(name, inside, n);
    name[n] = 0;

    const char *rest = inside + n;
    int many = name[0] == '@' || name[0] == '*';
    char *all = many ? joined_params() : NULL;
    const char *value = many ? (sh.nparams ? all : NULL) : param_value(name, number);
    int err = 0;

    if (!*rest) {
        if (many) {
            add_params(e, name[0] == '*', in_double);
        } else if (value) {
            add_string(e, value, kind);
        } else if (sh.opt_nounset) {
            warn("%s: parameter not set", name);
            sh.fatal = 1;
            err = -1;
        }
        free(all);
        return err;
    }

    int colon = rest[0] == ':';
    char op = rest[colon];
    const char *word = rest + colon + 1;

    if (op == '-' || op == '=' || op == '?' || op == '+') {
        int missing = !value || (colon && !*value);

        if (op == '+') {
            if (!missing)
                err = expand_into(e, word, 0, in_double);
        } else if (!missing) {
            if (many)
                add_params(e, name[0] == '*', in_double);
            else
                add_string(e, value, kind);
        } else if (op == '-') {
            err = expand_into(e, word, 0, in_double);
        } else if (op == '=') {
            char *assigned = expand_one(word, 0);

            if (!assigned || !is_name(name) || var_set(name, assigned, 0) < 0) {
                if (assigned && !is_name(name))
                    warn("${%s}: cannot be assigned to", inside);
                sh.fatal = 1;
                err = -1;
            } else {
                add_string(e, assigned, kind);
            }
            free(assigned);
        } else {
            char *message = *word ? expand_one(word, 0) : NULL;

            warn("%s: %s", name, message ? message : "parameter not set");
            free(message);
            sh.fatal = 1;
            err = -1;
        }
    } else if (!colon && (op == '%' || op == '#')) {
        int longest = word[0] == op;
        char *pattern = expand_one(word + longest, 1);

        if (!pattern) {
            err = -1;
        } else if (!value && sh.opt_nounset && !many) {
            warn("%s: parameter not set", name);
            sh.fatal = 1;
            err = -1;
        } else {
            char *trimmed = trim(value ? value : "", pattern, op == '%', longest);

            add_string(e, trimmed, kind);
            free(trimmed);
        }
        free(pattern);
    } else {
        warn("${%s}: bad substitution", inside);
        sh.fatal = 1;
        err = -1;
    }
    free(all);
    return err;
}

static int add_command_output(struct expansion *e, const char *text, int in_double, int unparsed)
{
    char *output = command_output(text, unparsed);

    if (!output)
        return -1;
    add_string(e, output, in_double ? C_QUOTED : C_RESULT);
    free(output);
    return 0;
}

// Expands whatever the $ at text[*at] introduces, and moves *at past it.
static int expand_dollar(struct expansion *e, const char *text, size_t *at, int in_double)
{
    int kind = in_double ? C_QUOTED : C_RESULT;
    size_t i = *at, end = skip_dollar(text, i);
    char number[24];
    int c = (unsigned char)text[i + 1], err = 0;

    if (c == '{') {
        char *inside = xstrndup(text + i + 2, end > i + 2 && text[end - 1] == '}' ? end - i - 3 : 0);

        err = expand_braces(e, inside, in_double);
        free(inside);
    } else if (c == '(' && text[i + 2] == '(') {
        char *raw = xstrndup(text + i + 3, end >= i + 5 ? end - i - 5 : 0);
        // parameters and commands in the expression are expanded before it is worked out
        struct expansion inner = { { 0 }, { 0 } };
        long long result = 0;

        buf_reset(&inner.chars);
        err = expand_into(&inner, raw, X_HEREDOC, 1);
        if (!err && arith(inner.chars.s, &result) < 0) {
            sh.fatal = 1;
            err = -1;
        }
        if (!err) {
            snprintf(number, sizeof number, "%lld", result);
            add_string(e, number, kind);
        }
        expansion_free(&inner);
        free(raw);
    } else if (c == '(') {
        char *command = xstrndup(text + i + 2, end > i + 3 ? end - i - 3 : 0);

        err = add_command_output(e, command, in_double, 0);
        free(command);
    } else if (isalpha(c) || c == '_') {
        size_t n = 1;

        while (isalnum((unsigned char)text[i + 1 + n]) || text[i + 1 + n] == '_')
            n++;
        char *name = xstrndup(text + i + 1, n);
        const char *value = var_get(name);

        if (value) {
            add_string(e, value, kind);
        } else if (sh.opt_nounset) {
            warn("%s: parameter not set", name);
            sh.fatal = 1;
            err = -1;
        }
        free(name);
        end = i + 1 + n;
    } else if (c == '@' || c == '*') {
        add_params(e, c == '*', in_double);
        end = i + 2;
    } else if (isdigit(c) || is_special(c)) {
        char name[2] = { (char)c, 0 };
        const char *value = param_value(name, number);

        if (value) {
            add_string(e, value, kind);
        } else if (sh.opt_nounset && c != '!') {
            warn("%s: parameter not set", name);
            sh.fatal = 1;
            err = -1;
        }
        end = i + 2;
    } else {
        // a $ that introduces nothing is itself
        add(e, '$', in_double ? C_QUOTED : C_LITERAL);
        end = i + 1;
    }
    *at = end;
    return err;
}

// Expands the command between two backquotes, the first of which is at text[*at].
static int expand_backtick(struct expansion *e, const char *text, size_t *at, int in_double)
{
    size_t i = *at + 1, end = skip_backtick(text, i);
    struct buf command = { 0 };

    buf_reset(&command);
    for (; i < end && text[i] != '`'; i++) {
        if (text[i] == '\\' && (text[i + 1] == '$' || text[i + 1] == '`' || text[i + 1] == '\\' ||
                                (in_double && text[i + 1] == '"')))
            i++;
        buf_putc(&command, text[i]);
    }
    // what is between backquotes is only parsed now
    int err = add_command_output(e, command.s, in_double, 1);

    buf_free(&command);
    *at = end;
    return err;
}

static int expand_into(struct expansion *e, const char *text, int flags, int in_double)
{
    int heredoc = flags & X_HEREDOC;
    size_t i = 0;

    if ((flags & X_TILDE) && text[0] == '~') {
        // ~ alone is $HOME, and ~name the home of the user called that; a name with anything
        // quoted in it is left as it is
        size_t n = 1 + strcspn(text + 1, "/");
        const char *home = NULL;
        char *user = NULL;

        if (n == 1) {
            home = var_get("HOME");
        } else {
            size_t plain = 1;

            while (plain < n && (isalnum((unsigned char)text[plain]) || strchr("._-", text[plain])))
                plain++;
            if (plain == n) {
                const struct passwd *pw = getpwnam(user = xstrndup(text + 1, n - 1));

                if (pw)
                    home = pw->pw_dir;
            }
        }
        if (home) {
            add_string(e, home, C_QUOTED);
            i = n;
        }
        free(user);
    }

    while (text[i]) {
        int c = (unsigned char)text[i];

        if (c == '$') {
            if (expand_dollar(e, text, &i, in_double) < 0)
                return -1;
        } else if (c == '`') {
            if (expand_backtick(e, text, &i, in_double) < 0)
                return -1;
        } else if (c == '\\') {
            int next = (unsigned char)text[i + 1];

            if (!in_double) {
                if (next)
                    add(e, next, C_QUOTED);
                i += next ? 2 : 1;
            } else if (next == '$' || next == '`' || next == '\\' || (next == '"' && !heredoc)) {
                add(e, next, C_QUOTED);
                i += 2;
            } else if (next == '\n') {
                i += 2;
            } else {
                add(e, c, C_QUOTED);
                i++;
            }
        } else if (c == '"' && !heredoc) {
            // an empty pair of quotes still makes a field
            if (!in_double) {
                size_t before = e->chars.len;
                int after = (unsigned char)text[i + 1];

                // unless all that is in them is "$@" with no parameters
                if (!(after == '$' && text[i + 2] == '@' && text[i + 3] == '"' && sh.nparams == 0))
                    add(e, 0, C_EXISTS);
                (void)before;
            }
            in_double = !in_double;
            i++;
        } else if (c == '\'' && !in_double && !heredoc) {
            size_t end = skip_single(text, i + 1);

            add(e, 0, C_EXISTS);
            for (size_t k = i + 1; k < end && text[k] != '\''; k++)
                add(e, (unsigned char)text[k], C_QUOTED);
            i = end;
        } else {
            add(e, c, in_double ? C_QUOTED : C_LITERAL);
            i++;
        }
    }
    return 0;
}

// ---- file name matching

struct names {
    char **list;
    size_t count;
};

static void names_add(struct names *n, const char *s)
{
    n->list = xrealloc(n->list, (n->count + 2) * sizeof *n->list);
    n->list[n->count++] = xstrdup(s);
    n->list[n->count] = NULL;
}

static int has_wildcard(const char *pattern)
{
    for (; *pattern; pattern++) {
        if (*pattern == '\\' && pattern[1])
            pattern++;
        else if (*pattern == '*' || *pattern == '?' || *pattern == '[')
            return 1;
    }
    return 0;
}

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

// Adds to found the files that match pattern, one component of the path at a time; prefix
// is the part of the path already settled.
static void match_files(struct buf *prefix, const char *pattern, struct names *found)
{
    size_t prefix_len = prefix->len;

    while (*pattern == '/') {
        buf_putc(prefix, '/');
        pattern++;
    }
    if (!*pattern) {
        struct stat st;

        if (lstat(prefix->s, &st) == 0)
            names_add(found, prefix->s);
        prefix->len = prefix_len;
        prefix->s[prefix_len] = 0;
        return;
    }

    const char *slash = strchr(pattern, '/');
    char *component = slash ? xstrndup(pattern, (size_t)(slash - pattern)) : xstrdup(pattern);
    const char *rest = slash ? slash : "";
    size_t base = prefix->len;

    if (!has_wildcard(component)) {
        struct stat st;

        // the backslashes that kept characters from being wildcards have done their work
        for (const char *s = component; *s; s++) {
            if (*s == '\\' && s[1])
                s++;
            buf_putc(prefix, *s);
        }
        if (*rest)
            match_files(prefix, rest, found);
        else if (lstat(prefix->s, &st) == 0)
            names_add(found, prefix->s);
    } else {
        DIR *dir = opendir(base ? prefix->s : ".");
        struct dirent *entry;

        while (dir && (entry = readdir(dir)) != NULL) {
            const char *name = entry->d_name;

            // a name that begins with a dot is matched only by a pattern that does
            if (name[0] == '.' && component[0] != '.')
                continue;
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
                continue;
            if (fnmatch(component, name, 0) != 0)
                continue;
            buf_puts(prefix, name);
            if (*rest) {
                struct stat st;

                if (stat(prefix->s, &st) == 0 && S_ISDIR(st.st_mode))
                    match_files(prefix, rest, found);
            } else {
                names_add(found, prefix->s);
            }
            prefix->len = base;
            prefix->s[base] = 0;
        }
        if (dir)
            closedir(dir);
    }
    free(component);
    prefix->len = prefix_len;
    prefix->s[prefix_len] = 0;
}

// ---- from an expansion to fields

struct field {
    struct buf chars;
    // the same as a pattern, in which characters that came from quotes cannot be wildcards
    struct buf pattern;
    int wildcards;
    int exists;
};

static void field_add(struct field *f, int c, int kind)
{
    buf_putc(&f->chars, c);
    if (kind == C_QUOTED) {
        if (strchr("*?[]\\!-^", c))
            buf_putc(&f->pattern, '\\');
    } else if (c == '\\') {
        buf_putc(&f->pattern, '\\');
    } else if (c == '*' || c == '?' || c == '[') {
        f->wildcards = 1;
    }
    buf_putc(&f->pattern, c);
    f->exists = 1;
}

static void field_emit(struct field *f, struct names *out, int match)
{
    if (f->exists) {
        size_t before = out->count;

        if (match && f->wildcards && !sh.opt_noglob) {
            struct buf prefix = { 0 };

            buf_reset(&prefix);
            match_files(&prefix, f->pattern.s, out);
            buf_free(&prefix);
            qsort(out->list + before, out->count - before, sizeof *out->list, compare_names);
        }
        // a pattern that matches nothing is left as it was written
        if (out->count == before)
            names_add(out, f->chars.s ? f->chars.s : "");
    }
    buf_reset(&f->chars);
    buf_reset(&f->pattern);
    f->wildcards = f->exists = 0;
}

static void to_fields(const struct expansion *e, struct names *out)
{
    const char *ifs = var_get("IFS");
    struct field f = { { 0 }, { 0 }, 0, 0 };
    // a field has just been ended by blanks, which a following separator of another sort
    // belongs with
    int after_blank = 0;

    if (!ifs)
        ifs = " \t\n";
    buf_reset(&f.chars);
    buf_reset(&f.pattern);
    for (size_t i = 0; i < e->chars.len; i++) {
        int c = (unsigned char)e->chars.s[i], kind = e->kinds.s[i];

        if (kind == C_BREAK) {
            field_emit(&f, out, 1);
            after_blank = 0;
        } else if (kind == C_EXISTS) {
            f.exists = 1;
            after_blank = 0;
        } else if (kind == C_RESULT && c && strchr(ifs, c)) {
            if (c == ' ' || c == '\t' || c == '\n') {
                if (f.exists) {
                    field_emit(&f, out, 1);
                    after_blank = 1;
                }
            } else if (after_blank) {
                after_blank = 0;
            } else {
                f.exists = 1;
                field_emit(&f, out, 1);
            }
        } else {
            field_add(&f, c, kind);
            after_blank = 0;
        }
    }
    field_emit(&f, out, 1);
    buf_free(&f.chars);
    buf_free(&f.pattern);
}

int expand_words(const struct word *words, char ***argv, int *argc)
{
    struct names out = { NULL, 0 };

    out.list = xmalloc(sizeof *out.list);
    out.list[0] = NULL;
    for (const struct word *w = words; w; w = w->next) {
        struct expansion e = { { 0 }, { 0 } };

        buf_reset(&e.chars);
        buf_reset(&e.kinds);
        if (expand_into(&e, w->text, X_TILDE, 0) < 0) {
            expansion_free(&e);
            free_argv(out.list);
            return -1;
        }
        to_fields(&e, &out);
        expansion_free(&e);
    }
    *argv = out.list;
    if (argc)
        *argc = (int)out.count;
    return 0;
}

static char *to_string(const struct expansion *e, int pattern)
{
    struct buf out = { 0 };

    buf_reset(&out);
    buf_room(&out, e->chars.len);
    for (size_t i = 0; i < e->chars.len; i++) {
        int c = (unsigned char)e->chars.s[i], kind = e->kinds.s[i];

        if (kind == C_EXISTS)
            continue;
        if (kind == C_BREAK) {
            buf_putc(&out, ' ');
            continue;
        }
        if (pattern && ((kind == C_QUOTED && strchr("*?[]\\!-^", c)) || (kind != C_QUOTED && c == '\\')))
            buf_putc(&out, '\\');
        buf_putc(&out, c);
    }
    return out.s;
}

char *expand_one(const char *text, int pattern)
{
    struct expansion e = { { 0 }, { 0 } };
    char *result = NULL;

    buf_reset(&e.chars);
    buf_reset(&e.kinds);
    if (expand_into(&e, text, X_TILDE, 0) == 0)
        result = to_string(&e, pattern);
    expansion_free(&e);
    return result;
}

char *expand_heredoc(const char *body)
{
    struct expansion e = { { 0 }, { 0 } };
    char *result = NULL;

    buf_reset(&e.chars);
    buf_reset(&e.kinds);
    if (expand_into(&e, body, X_HEREDOC, 1) == 0)
        result = to_string(&e, 0);
    expansion_free(&e);
    return result;
}
