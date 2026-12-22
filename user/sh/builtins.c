// The commands the shell carries out itself.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "exec.h"
#include "input.h"
#include "sh.h"

int builtin_test(int argc, char **argv);

static int output(struct buf *b)
{
    int err = b->len ? write_all(1, b->s, b->len) : 0;

    buf_free(b);
    // a pipe whose reader has gone is how a pipeline ends early, and is not worth a message
    if (err && errno != EPIPE)
        warn("write error: %s", strerror(errno));
    return err ? 1 : 0;
}

// The number a command was given, or fallback if it was given none; -1 if it is not one.
static long number_arg(int argc, char **argv, long fallback)
{
    char *end;

    if (argc < 2)
        return fallback;
    long n = strtol(argv[1], &end, 10);

    if (!*argv[1] || *end || n < 0) {
        warn("%s: %s: not a number", argv[0], argv[1]);
        return -1;
    }
    return n;
}

static int b_true(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return 0;
}

static int b_false(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return 1;
}

static int b_echo(int argc, char **argv)
{
    struct buf b = { 0 };
    int first = 1, newline = 1;

    if (argc > 1 && strcmp(argv[1], "-n") == 0) {
        newline = 0;
        first = 2;
    }
    for (int i = first; i < argc; i++) {
        if (i > first)
            buf_putc(&b, ' ');
        buf_puts(&b, argv[i]);
    }
    if (newline)
        buf_putc(&b, '\n');
    return output(&b);
}

static int b_pwd(int argc, char **argv)
{
    struct buf b = { 0 };
    char *cwd = getcwd(NULL, 0);

    (void)argc;
    if (!cwd) {
        warn("%s: %s", argv[0], strerror(errno));
        return 1;
    }
    buf_printf(&b, "%s\n", cwd);
    free(cwd);
    return output(&b);
}

static int b_cd(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : var_get("HOME");
    int show = 0;

    if (!dir) {
        warn("cd: HOME is not set");
        return 1;
    }
    if (strcmp(dir, "-") == 0) {
        dir = var_get("OLDPWD");
        if (!dir) {
            warn("cd: OLDPWD is not set");
            return 1;
        }
        show = 1;
    }
    if (chdir(dir) < 0) {
        warn("cd: %s: %s", dir, strerror(errno));
        return 1;
    }

    const char *old = var_get("PWD");
    char *cwd = getcwd(NULL, 0);

    if (old)
        var_set("OLDPWD", old, 0);
    if (cwd) {
        var_set("PWD", cwd, 0);
        if (show) {
            struct buf b = { 0 };

            buf_printf(&b, "%s\n", cwd);
            output(&b);
        }
        free(cwd);
    }
    return 0;
}

static int b_exit(int argc, char **argv)
{
    long n = number_arg(argc, argv, sh.status);

    sh.status = n < 0 ? 2 : (int)(n & 0xff);
    sh.unwind = U_EXIT;
    return sh.status;
}

static int b_return(int argc, char **argv)
{
    long n = number_arg(argc, argv, sh.status);

    if (n < 0)
        return 2;
    if (!sh.function_depth) {
        warn("return: not in a function or a file read with \".\"");
        return 1;
    }
    sh.unwind = U_RETURN;
    return (int)(n & 0xff);
}

static int leave_loops(int argc, char **argv, enum unwind how)
{
    long n = number_arg(argc, argv, 1);

    if (n < 1) {
        if (n == 0)
            warn("%s: the number of loops must be at least 1", argv[0]);
        return 2;
    }
    if (sh.loop_depth) {
        sh.unwind = how;
        sh.unwind_count = n < sh.loop_depth ? (int)n : sh.loop_depth;
    }
    return 0;
}

static int b_break(int argc, char **argv)
{
    return leave_loops(argc, argv, U_BREAK);
}

static int b_continue(int argc, char **argv)
{
    return leave_loops(argc, argv, U_CONTINUE);
}

static void list_variable(const char *name, const char *value, int flags, void *arg)
{
    struct buf *b = arg;

    (void)flags;
    if (!value)
        return;
    buf_printf(b, "%s=", name);
    quote(b, value);
    buf_putc(b, '\n');
}

struct listing {
    struct buf text;
    int flag;
    const char *command;
};

static void list_flagged(const char *name, const char *value, int flags, void *arg)
{
    struct listing *l = arg;

    if (!(flags & l->flag))
        return;
    buf_printf(&l->text, "%s %s", l->command, name);
    if (value) {
        buf_putc(&l->text, '=');
        quote(&l->text, value);
    }
    buf_putc(&l->text, '\n');
}

// export and readonly: mark variables, giving them values on the way if asked.
static int mark(int argc, char **argv, int flag)
{
    int status = 0;

    if (argc == 1 || (argc == 2 && strcmp(argv[1], "-p") == 0)) {
        struct listing l = { { 0 }, flag, argv[0] };

        vars_each(list_flagged, &l);
        return output(&l.text);
    }
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        char *name = eq ? xstrndup(argv[i], (size_t)(eq - argv[i])) : xstrdup(argv[i]);

        if (!is_name(name)) {
            warn("%s: %s: not a name", argv[0], name);
            status = 1;
        } else if (eq) {
            // the value first, since a read-only variable takes no more
            if (var_set(name, eq + 1, 0) < 0)
                status = 1;
            else
                var_add_flags(name, flag);
        } else {
            var_add_flags(name, flag);
        }
        free(name);
    }
    return status;
}

static int b_export(int argc, char **argv)
{
    return mark(argc, argv, V_EXPORT);
}

static int b_readonly(int argc, char **argv)
{
    return mark(argc, argv, V_READONLY);
}

static int b_local(int argc, char **argv)
{
    int status = 0;

    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        char *name = eq ? xstrndup(argv[i], (size_t)(eq - argv[i])) : xstrdup(argv[i]);

        if (!is_name(name)) {
            warn("local: %s: not a name", name);
            status = 1;
        } else if (var_flags(name) & V_READONLY) {
            warn("local: %s: is read only", name);
            status = 1;
        } else if (local_save(name) < 0) {
            warn("local: not in a function");
            status = 1;
        } else if (eq) {
            var_set(name, eq + 1, 0);
        } else {
            // it starts out with no value, whatever the variable outside the function has
            int flags = var_flags(name);

            var_restore(name, NULL, 0);
            if (flags & V_EXPORT)
                var_add_flags(name, V_EXPORT);
        }
        free(name);
    }
    return status;
}

static int b_unset(int argc, char **argv)
{
    int functions = 0, status = 0, first = 1;

    if (argc > 1 && (strcmp(argv[1], "-f") == 0 || strcmp(argv[1], "-v") == 0)) {
        functions = argv[1][1] == 'f';
        first = 2;
    }
    for (int i = first; i < argc; i++) {
        if (functions || (first == 1 && !var_get(argv[i]) && function_exists(argv[i])))
            function_unset(argv[i]);
        else if (var_unset(argv[i]) < 0)
            status = 1;
    }
    return status;
}

static int set_option(char letter, int on)
{
    switch (letter) {
    case 'e': sh.opt_errexit = on; return 0;
    case 'u': sh.opt_nounset = on; return 0;
    case 'x': sh.opt_xtrace = on; return 0;
    case 'f': sh.opt_noglob = on; return 0;
    }
    return -1;
}

int set_options(const char *arg)
{
    for (const char *s = arg + 1; *s; s++)
        if (set_option(*s, arg[0] == '-') < 0)
            return -1;
    return 0;
}

static void replace_params(char **values, int count)
{
    char **params = xmalloc(((size_t)count + 1) * sizeof *params);

    for (int i = 0; i < count; i++)
        params[i] = xstrdup(values[i]);
    params[count] = NULL;
    if (sh.params_owned)
        free_argv(sh.params);
    sh.params = params;
    sh.nparams = count;
    sh.params_owned = 1;
}

static int b_set(int argc, char **argv)
{
    const struct {
        const char *name;
        int *flag;
    } names[] = {
        { "emacs", &sh.opt_emacs },     { "errexit", &sh.opt_errexit }, { "noglob", &sh.opt_noglob },
        { "nounset", &sh.opt_nounset }, { "xtrace", &sh.opt_xtrace },
    };
    int i = 1, params = 0;

    if (argc == 2 && (strcmp(argv[1], "-o") == 0 || strcmp(argv[1], "+o") == 0)) {
        struct buf b = { 0 };

        for (unsigned k = 0; k < sizeof names / sizeof names[0]; k++) {
            if (argv[1][0] == '-')
                buf_printf(&b, "%-15s %s\n", names[k].name, *names[k].flag ? "on" : "off");
            else
                buf_printf(&b, "set %co %s\n", *names[k].flag ? '-' : '+', names[k].name);
        }
        return output(&b);
    }

    if (argc == 1) {
        struct buf b = { 0 };

        vars_each(list_variable, &b);
        return output(&b);
    }
    for (; i < argc && (argv[i][0] == '-' || argv[i][0] == '+'); i++) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            params = 1;
            break;
        }
        if (strcmp(argv[i], "-") == 0) {
            i++;
            break;
        }
        if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "+o") == 0) && i + 1 < argc) {
            int found = 0;

            for (unsigned k = 0; k < sizeof names / sizeof names[0]; k++) {
                if (strcmp(argv[i + 1], names[k].name) == 0) {
                    *names[k].flag = argv[i][0] == '-';
                    found = 1;
                }
            }
            if (!found) {
                warn("set: %s: no such option", argv[i + 1]);
                return 2;
            }
            i++;
            continue;
        }
        if (set_options(argv[i]) < 0) {
            warn("set: %s: no such option", argv[i]);
            return 2;
        }
    }
    if (params || i < argc)
        replace_params(argv + i, argc - i);
    return 0;
}

static int b_shift(int argc, char **argv)
{
    long n = number_arg(argc, argv, 1);

    if (n < 0)
        return 2;
    if (n > sh.nparams) {
        warn("shift: %ld: there are not that many parameters", n);
        return 1;
    }
    if (sh.params_owned) {
        for (long i = 0; i < n; i++)
            free(sh.params[i]);
        memmove(sh.params, sh.params + n, ((size_t)(sh.nparams - n) + 1) * sizeof *sh.params);
    } else {
        sh.params += n;
    }
    sh.nparams -= (int)n;
    return 0;
}

static int is_ifs(const char *ifs, int c)
{
    return c && strchr(ifs, c) != NULL;
}

static int is_blank(int c)
{
    return c == ' ' || c == '\t' || c == '\n';
}

static int b_read(int argc, char **argv)
{
    struct buf line = { 0 }, escaped = { 0 };
    const char *ifs = var_get("IFS");
    int raw = 0, first = 1, ended = 0, status = 0;
    char *reply[] = { "REPLY", NULL };

    if (argc > 1 && strcmp(argv[1], "-r") == 0) {
        raw = 1;
        first = 2;
    }
    char **names = first < argc ? argv + first : reply;
    int nnames = first < argc ? argc - first : 1;

    if (!ifs)
        ifs = " \t\n";
    buf_reset(&line);
    buf_reset(&escaped);
    // one character at a time, so that nothing after the line is taken from whoever reads next
    while (!ended) {
        char c;
        ssize_t got = sh.interactive ? read_typed(0, &c, 1) : read(0, &c, 1);

        if (got < 0 && errno == EINTR) {
            // the interrupt key gives the line up; any other signal has its trap run, and
            // the line is waited for again
            traps_run();
            if (sh.interrupted) {
                status = 128 + SIGINT;
                break;
            }
            continue;
        }
        if (got <= 0) {
            status = 1;
            break;
        }
        if (c == '\\' && !raw) {
            do
                got = read(0, &c, 1);
            while (got < 0 && errno == EINTR);
            if (got <= 0) {
                status = 1;
                break;
            }
            // a line that ends with a backslash goes on with the next
            if (c != '\n') {
                buf_putc(&line, c);
                buf_putc(&escaped, 1);
            }
        } else if (c == '\n') {
            ended = 1;
        } else if (c) {
            buf_putc(&line, c);
            buf_putc(&escaped, 2);
        }
    }

    size_t at = 0, len = line.len;
#define SEPARATOR(i) (escaped.s[i] == 2 && is_ifs(ifs, (unsigned char)line.s[i]))
#define BLANK(i)     (SEPARATOR(i) && is_blank((unsigned char)line.s[i]))
    while (at < len && BLANK(at))
        at++;
    for (int k = 0; k < nnames; k++) {
        size_t start = at, end;

        if (k == nnames - 1) {
            // the last name takes all that is left, less the blanks at its end
            end = len;
            while (end > start && BLANK(end - 1))
                end--;
            at = len;
        } else {
            while (at < len && !SEPARATOR(at))
                at++;
            end = at;
            // one separator, with any blanks on either side of it
            while (at < len && BLANK(at))
                at++;
            if (at < len && SEPARATOR(at) && !BLANK(at)) {
                at++;
                while (at < len && BLANK(at))
                    at++;
            }
        }
        char *value = xstrndup(line.s + start, end - start);

        if (!is_name(names[k])) {
            warn("read: %s: not a name", names[k]);
            status = 2;
        } else if (var_set(names[k], value, 0) < 0) {
            status = 2;
        }
        free(value);
    }
#undef SEPARATOR
#undef BLANK
    buf_free(&line);
    buf_free(&escaped);
    return status;
}

static int b_eval(int argc, char **argv)
{
    struct buf text = { 0 };

    buf_reset(&text);
    for (int i = 1; i < argc; i++) {
        if (i > 1)
            buf_putc(&text, ' ');
        buf_puts(&text, argv[i]);
    }
    struct input *in = input_string(text.s);
    int line = sh.line, status = run_input(in);

    sh.line = line;
    input_free(in);
    buf_free(&text);
    return status;
}

static int b_dot(int argc, char **argv)
{
    char *found = NULL;
    int fd;

    if (argc < 2) {
        warn(".: the name of a file is needed");
        return 2;
    }
    // a name with no slash is looked for as a command's would be, then in this directory
    if (!strchr(argv[1], '/'))
        found = path_search(argv[1]);
    fd = open(found ? found : argv[1], O_RDONLY);
    free(found);
    if (fd < 0) {
        warn(".: %s: %s", argv[1], strerror(errno));
        return sh.interactive ? 1 : (sh.unwind = U_EXIT, sh.status = 127);
    }
    if (too_deep()) {
        warn(".: %s: files are nested too deeply", argv[1]);
        close(fd);
        sh.fatal = 1;
        return 1;
    }
    int keep = fcntl(fd, F_DUPFD_CLOEXEC, 10);
    if (keep >= 0) {
        close(fd);
        fd = keep;
    }

    char **params = sh.params;
    int nparams = sh.nparams, owned = sh.params_owned, line = sh.line;

    if (argc > 2) {
        sh.params = argv + 2;
        sh.nparams = argc - 2;
        sh.params_owned = 0;
    }
    struct input *in = input_fd(fd, 1, 0);

    sh.function_depth++;
    int status = run_input(in);
    sh.function_depth--;
    input_free(in);
    if (sh.unwind == U_RETURN)
        sh.unwind = U_NONE;
    if (argc > 2) {
        if (sh.params_owned)
            free_argv(sh.params);
        sh.params = params;
        sh.nparams = nparams;
        sh.params_owned = owned;
    }
    sh.line = line;
    return status;
}

static int b_exec(int argc, char **argv)
{
    if (argc == 1)
        return 0;

    char *path = strchr(argv[1], '/') ? xstrdup(argv[1]) : path_search(argv[1]);
    int err = errno;

    if (path) {
        char **env = vars_environ();

        execve(path, argv + 1, env);
        err = errno;
        free(env);
        free(path);
    }
    warn("exec: %s: %s", argv[1], err == ENOENT ? "not found" : spawn_error(err));
    sh.status = err == ENOENT ? 127 : 126;
    // a script has nothing to go on with
    if (!sh.interactive)
        sh.unwind = U_EXIT;
    return sh.status;
}

static int b_umask(int argc, char **argv)
{
    if (argc == 1) {
        struct buf b = { 0 };
        mode_t mask = umask(0);

        umask(mask);
        buf_printf(&b, "%04o\n", (unsigned)mask);
        return output(&b);
    }
    char *end;
    unsigned long mask = strtoul(argv[1], &end, 8);

    if (!*argv[1] || *end || mask > 0777) {
        warn("umask: %s: not a mode written in octal", argv[1]);
        return 2;
    }
    umask((mode_t)mask);
    return 0;
}

// What a name would run, for type and for command -v.
static int describe(const char *name, int brief, struct buf *b)
{
    int special = 0;
    const char *alias = alias_get(name);

    if (alias) {
        if (brief) {
            buf_printf(b, "alias %s=", name);
            quote(b, alias);
            buf_putc(b, '\n');
        } else {
            buf_printf(b, "%s is an alias for %s\n", name, alias);
        }
    } else if (function_exists(name)) {
        if (brief)
            buf_printf(b, "%s\n", name);
        else
            buf_printf(b, "%s is a function\n", name);
    } else if (builtin_find(name, &special)) {
        if (brief)
            buf_printf(b, "%s\n", name);
        else
            buf_printf(b, "%s is a command of the shell's own\n", name);
    } else {
        char *path = strchr(name, '/') ? (access(name, X_OK) == 0 ? xstrdup(name) : NULL) : path_search(name);

        if (!path) {
            if (!brief)
                warn("%s: not found", name);
            return 1;
        }
        if (brief)
            buf_printf(b, "%s\n", path);
        else
            buf_printf(b, "%s is %s\n", name, path);
        free(path);
    }
    return 0;
}

static int b_type(int argc, char **argv)
{
    struct buf b = { 0 };
    int status = 0;

    for (int i = 1; i < argc; i++)
        status |= describe(argv[i], 0, &b);
    return output(&b) | status;
}

// Reached only with an option, since "command name" is taken care of where commands are run.
static int b_command(int argc, char **argv)
{
    struct buf b = { 0 };
    int status = 0;

    if (argc < 2)
        return 0;
    if (strcmp(argv[1], "-v") != 0 && strcmp(argv[1], "-V") != 0) {
        warn("command: %s: no such option", argv[1]);
        return 2;
    }
    for (int i = 2; i < argc; i++)
        status |= describe(argv[i], argv[1][1] == 'v', &b);
    return output(&b) | status;
}

static const struct {
    const char *name;
    builtin_fn fn;
    // one of those that POSIX sets apart: found before functions, and assignments written
    // before it stay in force
    int special;
} table[] = {
    { ":", b_true, 1 },
    { ".", b_dot, 1 },
    { "[", builtin_test, 0 },
    { "alias", b_alias, 0 },
    { "bg", b_bg, 0 },
    { "break", b_break, 1 },
    { "cd", b_cd, 0 },
    { "command", b_command, 0 },
    { "continue", b_continue, 1 },
    { "echo", b_echo, 0 },
    { "eval", b_eval, 1 },
    { "exec", b_exec, 1 },
    { "exit", b_exit, 1 },
    { "export", b_export, 1 },
    { "false", b_false, 0 },
    { "fg", b_fg, 0 },
    { "history", b_history, 0 },
    { "jobs", b_jobs, 0 },
    { "kill", b_kill, 0 },
    { "local", b_local, 0 },
    { "pwd", b_pwd, 0 },
    { "read", b_read, 0 },
    { "readonly", b_readonly, 1 },
    { "return", b_return, 1 },
    { "set", b_set, 1 },
    { "shift", b_shift, 1 },
    { "test", builtin_test, 0 },
    { "trap", b_trap, 1 },
    { "true", b_true, 0 },
    { "type", b_type, 0 },
    { "umask", b_umask, 0 },
    { "unalias", b_unalias, 0 },
    { "unset", b_unset, 1 },
    { "wait", b_wait, 0 },
};

const char *builtin_name(unsigned i)
{
    return i < sizeof table / sizeof table[0] ? table[i].name : NULL;
}

builtin_fn builtin_find(const char *name, int *special)
{
    for (unsigned i = 0; i < sizeof table / sizeof table[0]; i++) {
        if (strcmp(table[i].name, name) == 0) {
            if (special)
                *special = table[i].special;
            return table[i].fn;
        }
    }
    return NULL;
}
