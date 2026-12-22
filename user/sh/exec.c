// Running commands.

#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "exec.h"
#include "input.h"
#include "sh.h"

struct shell sh;

// execute() calls itself for a command within a command, so what it calls has to keep its
// variables in a frame of its own and not have the compiler add them to execute()'s.
#define APART __attribute__((noinline))

// ---- descriptors

// Descriptors the shell keeps for itself are moved up here, out of the way of the ones
// that commands name.
#define FD_KEEP 10

void fds_save(struct saved_fds *s, int fd)
{
    if (s->count == SAVED_MAX)
        fatal("too many redirections in one command");

    int copy = fcntl(fd, F_DUPFD_CLOEXEC, FD_KEEP);

    s->saved = xrealloc(s->saved, (size_t)(s->count + 1) * sizeof *s->saved);
    s->saved[s->count].fd = fd;
    // one that was not open is closed again afterwards
    s->saved[s->count].copy = copy;
    s->count++;
}

void fds_restore(struct saved_fds *s)
{
    while (s->count > 0) {
        s->count--;
        int fd = s->saved[s->count].fd, copy = s->saved[s->count].copy;

        if (copy >= 0) {
            dup2(copy, fd);
            close(copy);
        } else {
            close(fd);
        }
    }
    free(s->saved);
    s->saved = NULL;
}

// Keeps what was redirected as it is now, for exec with no command.
static void fds_forget(struct saved_fds *s)
{
    while (s->count > 0)
        if (s->saved[--s->count].copy >= 0)
            close(s->saved[s->count].copy);
    free(s->saved);
    s->saved = NULL;
}

// Puts an open descriptor in the place of fd, remembering what was there.
static void fd_replace(struct saved_fds *s, int fd, int with)
{
    fds_save(s, fd);
    if (with != fd) {
        dup2(with, fd);
        close(with);
    } else {
        fcntl(fd, F_SETFD, 0);
    }
}

static int close_on_exec(int fd)
{
    return fcntl(fd, F_SETFD, FD_CLOEXEC);
}

// A file with the text in it, open for reading and already removed.
static int heredoc_fd(const char *text)
{
    const char *dir = var_get("TMPDIR");
    struct buf path = { 0 };

    buf_printf(&path, "%s/sh.XXXXXX", dir && *dir ? dir : "/tmp");
    int fd = mkstemp(path.s);
    if (fd < 0) {
        warn("here-document: %s: %s", path.s, strerror(errno));
        buf_free(&path);
        return -1;
    }
    int ok = write_all(fd, text, strlen(text)) == 0;
    close(fd);
    fd = ok ? open(path.s, O_RDONLY) : -1;
    if (fd < 0)
        warn("here-document: %s", strerror(errno));
    unlink(path.s);
    buf_free(&path);
    return fd;
}

static int redir_apply(const struct redir *r, struct saved_fds *s)
{
    int fd = -1;

    if (r->op == R_HERE) {
        char *text = r->literal ? xstrdup(r->body) : expand_heredoc(r->body);

        if (!text)
            return -1;
        fd = heredoc_fd(text);
        free(text);
        if (fd < 0)
            return -1;
        fd_replace(s, r->fd, fd);
        return 0;
    }

    char *target = expand_one(r->target->text, 0);
    if (!target)
        return -1;

    if (r->op == R_DUP_IN || r->op == R_DUP_OUT) {
        int err = 0;

        if (strcmp(target, "-") == 0) {
            fds_save(s, r->fd);
            close(r->fd);
        } else if (*target && strspn(target, "0123456789") == strlen(target)) {
            int from = atoi(target);

            if (from != r->fd) {
                // tested first, so that a failure leaves nothing to undo
                if (fcntl(from, F_GETFD) < 0) {
                    warn("%s: not an open descriptor", target);
                    err = -1;
                } else {
                    fds_save(s, r->fd);
                    dup2(from, r->fd);
                }
            }
        } else {
            warn("%s: not a descriptor", target);
            err = -1;
        }
        free(target);
        return err;
    }

    switch (r->op) {
    case R_IN: fd = open(target, O_RDONLY); break;
    case R_OUT:
    case R_CLOBBER: fd = open(target, O_WRONLY | O_CREAT | O_TRUNC, 0666); break;
    case R_APPEND: fd = open(target, O_WRONLY | O_CREAT | O_APPEND, 0666); break;
    case R_RDWR: fd = open(target, O_RDWR | O_CREAT, 0666); break;
    default: break;
    }
    if (fd < 0) {
        warn("%s: %s", target, strerror(errno));
        free(target);
        return -1;
    }
    free(target);
    fd_replace(s, r->fd, fd);
    return 0;
}

int redirs_apply(const struct redir *r, struct saved_fds *s)
{
    for (; r; r = r->next) {
        if (redir_apply(r, s) < 0) {
            fds_restore(s);
            return -1;
        }
    }
    return 0;
}

// ---- functions

struct function {
    struct function *next;
    char *name;
    // the body as text, and as parsed from it
    char *text;
    struct arena *arena;
    struct node *body;
    // more than one while it is running, when a new definition must not take it away
    int refs;
};

static struct function *functions;

static void function_release(struct function *f)
{
    if (--f->refs > 0)
        return;
    arena_free(f->arena);
    free(f->name);
    free(f->text);
    free(f);
}

static struct function *function_find(const char *name)
{
    for (struct function *f = functions; f; f = f->next)
        if (strcmp(f->name, name) == 0)
            return f;
    return NULL;
}

int function_exists(const char *name)
{
    return function_find(name) != NULL;
}

void functions_each(void (*fn)(const char *name, void *arg), void *arg)
{
    for (struct function *f = functions; f; f = f->next)
        fn(f->name, arg);
}

int function_unset(const char *name)
{
    for (struct function **at = &functions; *at; at = &(*at)->next) {
        if (strcmp((*at)->name, name) == 0) {
            struct function *f = *at;

            *at = f->next;
            function_release(f);
            return 0;
        }
    }
    return 0;
}

static int function_define(const struct node *n)
{
    struct buf text = { 0 };
    struct function *f = xmalloc(sizeof *f);

    unparse(n->left, &text);
    f->name = xstrdup(n->name);
    f->text = text.s;
    f->arena = arena_new();
    f->refs = 1;

    // the definition is in memory that goes when the command that made it has run, so the
    // function keeps a parse of its own
    struct input *in = input_string(f->text);

    in->no_aliases = 1;
    int parsed = parse_command(in, f->arena, &f->body);

    input_free(in);
    if (parsed != 1 || !f->body) {
        warn("%s: the function could not be kept", n->name);
        function_release(f);
        return 1;
    }
    function_unset(n->name);
    f->next = functions;
    functions = f;
    return 0;
}

void functions_text(struct buf *out)
{
    for (struct function *f = functions; f; f = f->next)
        buf_printf(out, "%s() %s\n", f->name, f->text);
}

// ---- programs

static int is_program(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

char *path_search(const char *name)
{
    const char *path = var_get("PATH");
    int found_unusable = 0;
    struct buf full = { 0 };

    if (!path)
        path = "/bin:/usr/bin";
    for (;;) {
        const char *end = strchr(path, ':');
        size_t len = end ? (size_t)(end - path) : strlen(path);

        buf_reset(&full);
        // an empty entry is the current directory
        if (len) {
            buf_put(&full, path, len);
            buf_putc(&full, '/');
        }
        buf_puts(&full, name);
        if (is_program(full.s)) {
            if (access(full.s, X_OK) == 0)
                return full.s;
            found_unusable = 1;
        }
        if (!end)
            break;
        path = end + 1;
    }
    buf_free(&full);
    errno = found_unusable ? EACCES : ENOENT;
    return NULL;
}

// The environment for a program: the exported variables, with the assignments written
// before the command name in place of any they give again.
static char **program_environ(char **assigned)
{
    char **base = vars_environ();
    size_t n = 0, extra = 0;

    while (base[n])
        n++;
    while (assigned && assigned[extra])
        extra++;

    char **env = xmalloc((n + extra + 1) * sizeof *env);
    size_t count = 0;

    for (size_t i = 0; i < n; i++) {
        size_t name_len = (size_t)(strchr(base[i], '=') - base[i]) + 1;
        int replaced = 0;

        for (size_t k = 0; k < extra && !replaced; k++)
            replaced = strncmp(assigned[k], base[i], name_len) == 0;
        if (!replaced)
            env[count++] = base[i];
    }
    for (size_t k = 0; k < extra; k++)
        env[count++] = assigned[k];
    env[count] = NULL;
    free(base);
    return env;
}

// Starts a program without waiting for it. Returns its process id, or -1 with *status set
// to what the command's status is to be.
static pid_t spawn_program(char **argv, char **assigned, int *status)
{
    char *found = strchr(argv[0], '/') ? xstrdup(argv[0]) : path_search(argv[0]);

    if (!found) {
        warn("%s: %s", argv[0], errno == EACCES ? "may not be run" : "not found");
        *status = errno == EACCES ? 126 : 127;
        return -1;
    }

    char **env = program_environ(assigned);
    pid_t pid = -1;
    int err = shell_spawn(&pid, found, argv, env);

    if (err == ENOEXEC) {
        // a file of commands with no line at its top to say what runs it is run by the shell
        size_t argc = 0;

        while (argv[argc])
            argc++;
        char **with = xmalloc((argc + 2) * sizeof *with);

        with[0] = (char *)self_path();
        with[1] = found;
        memcpy(with + 2, argv + 1, argc * sizeof *with);
        err = shell_spawn(&pid, self_path(), with, env);
        free(with);
    }
    if (err) {
        warn("%s: %s", argv[0], spawn_error(err));
        *status = err == ENOENT ? 127 : 126;
        pid = -1;
    }
    free(env);
    free(found);
    return pid;
}

// ---- another shell in place of a copy of this one

struct preamble {
    struct buf text;
};

static void add_variable(const char *name, const char *value, int flags, void *arg)
{
    struct preamble *p = arg;

    // exported ones reach the new shell as every program's environment does
    if (value && !(flags & V_EXPORT)) {
        buf_puts(&p->text, name);
        buf_putc(&p->text, '=');
        quote(&p->text, value);
        buf_putc(&p->text, '\n');
    }
    if (!value && (flags & V_EXPORT))
        buf_printf(&p->text, "export %s\n", name);
    if (flags & V_READONLY)
        buf_printf(&p->text, "readonly %s\n", name);
}

// Starts a shell that runs text as this one would have, had it been able to split in two:
// with the same variables, functions, parameters and options. Returns its process id or -1.
// Aliases are put in place in the text only if it is unparsed.
static pid_t spawn_subshell(const char *text, int unparsed)
{
    struct preamble pre = { { 0 } };
    int state[2] = { -1, -1 };
    char info[64], options[8];
    pid_t pid = -1;

    buf_reset(&pre.text);
    vars_each(add_variable, &pre);
    functions_text(&pre.text);
    // last, so that the definitions before them are read as they were written
    aliases_text(&pre.text);
    // what cannot go in the environment is read by the new shell from a pipe before it
    // does anything else
    if (pre.text.len) {
        if (pipe(state) < 0) {
            warn("pipe: %s", strerror(errno));
            buf_free(&pre.text);
            return -1;
        }
        close_on_exec(state[1]);
    }
    snprintf(info, sizeof info, "%d,%d,%d,%d,%d", state[0], sh.status, (int)sh.pid, (int)sh.last_bg, unparsed);
    snprintf(options, sizeof options, "-%s%s%s%s", sh.opt_errexit ? "e" : "", sh.opt_nounset ? "u" : "",
             sh.opt_xtrace ? "x" : "", sh.opt_noglob ? "f" : "");

    char **argv = xmalloc(((size_t)sh.nparams + 8) * sizeof *argv);
    int argc = 0;

    argv[argc++] = (char *)self_path();
    argv[argc++] = "--sub";
    argv[argc++] = info;
    if (options[1])
        argv[argc++] = options;
    argv[argc++] = "-c";
    argv[argc++] = (char *)text;
    argv[argc++] = (char *)sh.name;
    for (int i = 0; i < sh.nparams; i++)
        argv[argc++] = sh.params[i];
    argv[argc] = NULL;

    char **env = vars_environ();
    int err = shell_spawn(&pid, self_path(), argv, env);

    free(env);
    free(argv);
    if (err) {
        warn("%s: %s", self_path(), spawn_error(err));
        pid = -1;
    }
    if (state[0] >= 0) {
        close(state[0]);
        if (pid > 0) {
            // a shell that ended before reading this must not take the writer with it
            void (*old)(int) = signal(SIGPIPE, SIG_IGN);

            write_all(state[1], pre.text.s, pre.text.len);
            signal(SIGPIPE, old);
        }
        close(state[1]);
    }
    buf_free(&pre.text);
    return pid;
}

char *command_output(const char *text, int unparsed)
{
    struct saved_fds saved = { .count = 0 };
    struct buf out = { 0 };
    int fds[2];

    buf_reset(&out);
    sh.substitutions++;
    // nothing to run gives nothing, without starting a shell to find that out
    if (text[strspn(text, " \t\n")] == 0) {
        sh.substitution_status = 0;
        return out.s;
    }
    if (pipe(fds) < 0) {
        warn("pipe: %s", strerror(errno));
        buf_free(&out);
        return NULL;
    }
    close_on_exec(fds[0]);
    fd_replace(&saved, 1, fds[1]);
    // not part of whatever job the command this is in the middle of is being started as
    struct job *outer = job_launching();
    job_set_launching(NULL);
    pid_t pid = spawn_subshell(text, unparsed);
    job_set_launching(outer);
    fds_restore(&saved);

    if (pid > 0) {
        char chunk[256];
        ssize_t got;

        while ((got = read(fds[0], chunk, sizeof chunk)) > 0 || (got < 0 && errno == EINTR))
            for (ssize_t i = 0; i < got; i++)
                if (chunk[i])
                    buf_putc(&out, chunk[i]);
        sh.substitution_status = wait_for(pid);
    } else {
        sh.substitution_status = 127;
    }
    close(fds[0]);
    while (out.len && out.s[out.len - 1] == '\n')
        out.s[--out.len] = 0;
    return out.s;
}

// ---- commands

// What is known of a command once its words have been expanded.
enum how { H_PROGRAM, H_BUILTIN, H_FUNCTION, H_NOTHING, H_COMPOUND, H_SUBSHELL };

struct prepared {
    struct node *n;
    enum how how;
    char **argv;
    int argc;
    builtin_fn builtin;
    int special;
    struct function *function;
    // the expansion of its words failed
    int failed;
    // how many command substitutions had been run before its words were expanded
    unsigned substitutions;
};

static void prepare(struct node *n, struct prepared *p)
{
    memset(p, 0, sizeof *p);
    p->n = n;
    p->substitutions = sh.substitutions;
    if (n->kind == N_SUBSHELL) {
        p->how = H_SUBSHELL;
        return;
    }
    if (n->kind != N_SIMPLE) {
        p->how = H_COMPOUND;
        return;
    }
    if (expand_words(n->words, &p->argv, &p->argc) < 0) {
        p->failed = 1;
        p->how = H_NOTHING;
        return;
    }
    if (p->argc == 0) {
        p->how = H_NOTHING;
        return;
    }

    int skip_functions = 0;
    // "command name" runs name even if a function has been given the same name
    while (p->argc > 1 && strcmp(p->argv[0], "command") == 0 && p->argv[1][0] != '-') {
        free(p->argv[0]);
        memmove(p->argv, p->argv + 1, (size_t)p->argc * sizeof *p->argv);
        p->argc--;
        skip_functions = 1;
    }
    const char *name = p->argv[0];

    p->builtin = builtin_find(name, &p->special);
    p->function = skip_functions || strchr(name, '/') ? NULL : function_find(name);
    if (p->builtin && p->special)
        p->how = H_BUILTIN;
    else if (p->function)
        p->how = H_FUNCTION;
    else if (p->builtin)
        p->how = H_BUILTIN;
    else
        p->how = H_PROGRAM;
}

static void prepared_free(struct prepared *p)
{
    free_argv(p->argv);
    p->argv = NULL;
}

// Expands the assignments written before a command name to "name=value" strings.
static char **expand_assignments(const struct word *assigns)
{
    size_t count = 0;

    for (const struct word *w = assigns; w; w = w->next)
        count++;
    char **list = xmalloc((count + 1) * sizeof *list);

    count = 0;
    for (const struct word *w = assigns; w; w = w->next) {
        const char *eq = strchr(w->text, '=');
        char *value = expand_one(eq + 1, 0);

        if (!value) {
            list[count] = NULL;
            free_argv(list);
            return NULL;
        }
        struct buf b = { 0 };

        buf_put(&b, w->text, (size_t)(eq - w->text) + 1);
        buf_puts(&b, value);
        free(value);
        list[count++] = b.s;
    }
    list[count] = NULL;
    return list;
}

static void trace(char **assigned, char **argv)
{
    struct buf line = { 0 };

    buf_puts(&line, "+");
    for (char **a = assigned; a && *a; a++)
        buf_printf(&line, " %s", *a);
    for (char **a = argv; a && *a; a++)
        buf_printf(&line, " %s", *a);
    buf_putc(&line, '\n');
    write_all(2, line.s, line.len);
    buf_free(&line);
}

// Sets variables from "name=value" strings. With old, the values they had are kept there to
// be put back by restore_variables().
struct old_value {
    char *name;
    char *value;
    int flags;
};

static int set_variables(char **assigned, struct old_value **old)
{
    size_t count = 0;
    int err = 0;

    while (assigned[count])
        count++;
    if (old)
        *old = xmalloc((count + 1) * sizeof **old);
    for (size_t i = 0; i < count; i++) {
        char *eq = strchr(assigned[i], '=');
        char *name = xstrndup(assigned[i], (size_t)(eq - assigned[i]));

        if (old) {
            const char *was = var_get(name);

            (*old)[i].name = xstrdup(name);
            (*old)[i].value = was ? xstrdup(was) : NULL;
            (*old)[i].flags = var_flags(name);
        }
        if (var_set(name, eq + 1, 0) < 0)
            err = -1;
        free(name);
    }
    if (old)
        (*old)[count].name = NULL;
    return err;
}

static void restore_variables(struct old_value *old)
{
    for (struct old_value *o = old; o && o->name; o++) {
        var_restore(o->name, o->value, o->flags);
        free(o->name);
        free(o->value);
    }
    free(old);
}

// The variables that the function now running has made its own.
struct locals {
    struct old_value *saved;
    size_t count;
};

static struct locals *locals;

int local_save(const char *name)
{
    struct locals *l = locals;

    if (!l)
        return -1;
    for (size_t i = 0; i < l->count; i++)
        if (strcmp(l->saved[i].name, name) == 0)
            return 0;

    const char *was = var_get(name);

    l->saved = xrealloc(l->saved, (l->count + 2) * sizeof *l->saved);
    l->saved[l->count].name = xstrdup(name);
    l->saved[l->count].value = was ? xstrdup(was) : NULL;
    l->saved[l->count].flags = var_flags(name);
    l->saved[++l->count].name = NULL;
    return 0;
}

#define FUNCTION_DEPTH_MAX 100
// what one more function, and the largest command in it, may need of the stack
#define FUNCTION_STACK (6 * 1024)

const char *spawn_error(int err)
{
#ifdef __pimix__
    return posix_spawn_strerror_np(err);
#else
    return strerror(err);
#endif
}

int too_deep(void)
{
#ifdef __pimix__
    // the stack ends where the heap does, and going past that ends the shell
    if ((char *)__builtin_frame_address(0) - (char *)sbrk(0) < FUNCTION_STACK)
        return 1;
#endif
    return sh.function_depth >= FUNCTION_DEPTH_MAX;
}

static int call_function(struct function *f, int argc, char **argv)
{
    char **params = sh.params;
    int nparams = sh.nparams, owned = sh.params_owned, loop_depth = sh.loop_depth;
    struct locals mine = { NULL, 0 }, *outer = locals;

    // a function that calls itself without end would otherwise run the shell out of stack
    if (too_deep()) {
        warn("%s: functions are nested too deeply", argv[0]);
        sh.fatal = 1;
        return 1;
    }
    sh.params = argv + 1;
    sh.nparams = argc - 1;
    sh.params_owned = 0;
    sh.loop_depth = 0;
    locals = &mine;
    sh.function_depth++;
    f->refs++;
    int status = execute(f->body);
    function_release(f);
    sh.function_depth--;
    locals = outer;
    restore_variables(mine.saved);
    sh.loop_depth = loop_depth;
    // "set --" in the function may have replaced them with a list of its own
    if (sh.params_owned)
        free_argv(sh.params);
    sh.params = params;
    sh.nparams = nparams;
    sh.params_owned = owned;
    if (sh.unwind == U_RETURN)
        sh.unwind = U_NONE;
    return sh.unwind == U_EXIT ? sh.status : status;
}

// Runs a prepared simple command that is not a program, here in the shell.
static int run_here(struct prepared *p)
{
    struct node *n = p->n;
    struct saved_fds saved = { .count = 0 };
    struct old_value *old = NULL;
    char **assigned = expand_assignments(n->assigns);
    int status;

    if (!assigned || p->failed) {
        free_argv(assigned);
        return 1;
    }
    if (sh.opt_xtrace && (p->argc || assigned[0]))
        trace(assigned, p->argv);
    if (redirs_apply(n->redirs, &saved) < 0) {
        free_argv(assigned);
        return 1;
    }

    if (p->how == H_NOTHING) {
        // assignments with no command are the shell's own variables; the status is that of
        // the last command substitution in the command, if there was one
        if (set_variables(assigned, NULL) < 0)
            status = sh.fatal = 1;
        else
            status = sh.substitutions != p->substitutions ? sh.substitution_status : 0;
    } else {
        int keep = p->how == H_BUILTIN && p->special;

        status = set_variables(assigned, keep ? NULL : &old) < 0 ? 1 : 0;
        // a special command whose assignments cannot be made ends a script, as they alone would
        if (status && keep)
            sh.fatal = 1;
        if (!status && p->how == H_FUNCTION)
            status = call_function(p->function, p->argc, p->argv);
        else if (!status)
            status = p->builtin(p->argc, p->argv);
        restore_variables(old);
    }
    // exec with no command is how a script redirects itself from then on
    if (p->how == H_BUILTIN && p->argc == 1 && strcmp(p->argv[0], "exec") == 0)
        fds_forget(&saved);
    else
        fds_restore(&saved);
    free_argv(assigned);
    return status;
}

// Starts a prepared program. Returns its process id, or -1 with *status set.
static pid_t start_program(struct prepared *p, int *status)
{
    struct saved_fds saved = { .count = 0 };
    char **assigned = expand_assignments(p->n->assigns);
    pid_t pid = -1;

    *status = 1;
    if (!assigned)
        return -1;
    if (sh.opt_xtrace)
        trace(assigned, p->argv);
    if (redirs_apply(p->n->redirs, &saved) == 0) {
        pid = spawn_program(p->argv, assigned, status);
        fds_restore(&saved);
    }
    free_argv(assigned);
    return pid;
}

// Starts a command of any kind as a process of its own.
static pid_t start_process(struct prepared *p, int *status)
{
    if (p->how == H_PROGRAM)
        return start_program(p, status);

    // Whatever else it is, it is run by another shell from its text. For a subshell that
    // is what is between the parentheses, with the redirections applied here.
    struct saved_fds saved = { .count = 0 };
    struct buf text = { 0 };
    pid_t pid = -1;

    *status = 1;
    if (p->failed)
        return -1;
    if (p->how == H_SUBSHELL) {
        unparse(p->n->left, &text);
        if (redirs_apply(p->n->redirs, &saved) < 0) {
            buf_free(&text);
            return -1;
        }
    } else if (p->n->kind == N_SIMPLE && p->argv) {
        unparse_expanded(p->n, p->argv, &text);
    } else {
        unparse(p->n, &text);
    }
    pid = spawn_subshell(text.s, 0);
    if (pid < 0)
        *status = 127;
    fds_restore(&saved);
    buf_free(&text);
    return pid;
}

static int run_compound(struct node *n);

// Runs a prepared command and waits for it.
static int run_prepared(struct prepared *p)
{
    int status = 1;

    switch (p->how) {
    case H_PROGRAM:
    case H_SUBSHELL: {
        struct job *job = job_begin(p->n, 0);

        start_process(p, &status);
        return job_finish(job, status);
    }
    case H_COMPOUND:
        return run_compound(p->n);
    default:
        return run_here(p);
    }
}

// ---- pipelines

#define PIPELINE_MAX 24

static int flatten(struct node *n, struct node **list, int count)
{
    if (n->kind == N_PIPE) {
        count = flatten(n->left, list, count);
        if (count < 0 || count == PIPELINE_MAX)
            return -1;
        list[count++] = n->right;
        return count;
    }
    if (count == PIPELINE_MAX)
        return -1;
    list[count++] = n;
    return count;
}

static APART int run_pipeline(struct node *n)
{
    struct node *elements[PIPELINE_MAX];
    struct prepared *prepared;
    pid_t pids[PIPELINE_MAX];
    int statuses[PIPELINE_MAX];
    int count = flatten(n, elements, 0);

    if (count < 0) {
        warn("too many commands in one pipeline");
        return 1;
    }
    prepared = xmalloc((size_t)count * sizeof *prepared);
    for (int i = 0; i < count; i++)
        prepare(elements[i], &prepared[i]);

    // The last command is run by this shell itself if it is not a program, so that what it
    // sets ("... | read line") is still set afterwards. Any before it are processes, which a
    // write to a pipe that nothing reads any more can end without ending this shell.
    // With job control the whole pipeline is processes, which the keys that interrupt and
    // stop then reach as one.
    int here = -1;
    if (!sh.monitor && prepared[count - 1].how != H_PROGRAM && prepared[count - 1].how != H_SUBSHELL)
        here = count - 1;

    struct job *job = job_begin(n, 0);

    int in = -1, here_in = -1, failed = 0;
    for (int i = 0; i < count; i++) {
        int fds[2] = { -1, -1 };

        pids[i] = -1;
        statuses[i] = 1;
        if (i < count - 1 && !failed) {
            if (pipe(fds) < 0) {
                warn("pipe: %s", strerror(errno));
                failed = 1;
            } else {
                close_on_exec(fds[0]);
                close_on_exec(fds[1]);
            }
        }
        if (failed) {
            if (in >= 0)
                close(in);
            in = -1;
            continue;
        }
        if (i == here) {
            here_in = in;
        } else {
            struct saved_fds saved = { .count = 0 };

            if (in >= 0)
                fd_replace(&saved, 0, in);
            if (fds[1] >= 0)
                fd_replace(&saved, 1, fds[1]);
            pids[i] = start_process(&prepared[i], &statuses[i]);
            fds_restore(&saved);
        }
        in = fds[0];
    }
    job_launched();

    if (here >= 0 && !failed) {
        struct saved_fds saved = { .count = 0 };
        int loop_depth = sh.loop_depth, function_depth = sh.function_depth;

        if (here_in >= 0)
            fd_replace(&saved, 0, here_in);
        // as part of a pipeline it is cut off from the loops and functions around it
        sh.loop_depth = sh.function_depth = 0;
        statuses[here] = run_prepared(&prepared[here]);
        sh.loop_depth = loop_depth;
        sh.function_depth = function_depth;
        // an exit there ends that part of the pipeline, not the shell
        if (sh.unwind != U_NONE) {
            if (sh.unwind == U_EXIT)
                statuses[here] = sh.status;
            sh.unwind = U_NONE;
        }
        // giving back what was redirected closes the pipe, which ends a writer still at work
        fds_restore(&saved);
    } else if (here_in >= 0) {
        close(here_in);
    }

    // the status is that of the last command, whether this shell ran it or waited for it
    int last = job_finish(job, statuses[count - 1]);

    if (pids[count - 1] > 0)
        statuses[count - 1] = last;
    for (int i = 0; i < count; i++)
        prepared_free(&prepared[i]);
    free(prepared);
    return failed ? 1 : statuses[count - 1];
}

// ---- compound commands

static int run_loop(struct node *n)
{
    int status = 0;

    sh.loop_depth++;
    for (;;) {
        sh.no_errexit++;
        int condition = execute(n->left);
        sh.no_errexit--;
        if (sh.unwind == U_NONE) {
            if ((condition == 0) != (n->kind == N_WHILE))
                break;
            status = n->right ? execute(n->right) : 0;
        }
        if (sh.unwind == U_BREAK || sh.unwind == U_CONTINUE) {
            int stop = sh.unwind == U_BREAK || sh.unwind_count > 1;

            // one that names an outer loop is left for that loop to act on
            if (--sh.unwind_count <= 0)
                sh.unwind = U_NONE;
            if (stop)
                break;
            status = 0;
        } else if (sh.unwind != U_NONE) {
            break;
        }
    }
    sh.loop_depth--;
    return status;
}

static int run_for(struct node *n)
{
    char **values;
    int count, status = 0;

    if (n->has_in) {
        if (expand_words(n->words, &values, &count) < 0)
            return 1;
    } else {
        values = xmalloc(((size_t)sh.nparams + 1) * sizeof *values);
        for (count = 0; count < sh.nparams; count++)
            values[count] = xstrdup(sh.params[count]);
        values[count] = NULL;
    }

    sh.loop_depth++;
    for (int i = 0; i < count; i++) {
        if (var_set(n->name, values[i], 0) < 0) {
            status = 1;
            break;
        }
        status = n->left ? execute(n->left) : 0;
        if (sh.unwind == U_BREAK || sh.unwind == U_CONTINUE) {
            int stop = sh.unwind == U_BREAK || sh.unwind_count > 1;

            if (--sh.unwind_count <= 0)
                sh.unwind = U_NONE;
            if (stop)
                break;
        } else if (sh.unwind != U_NONE) {
            break;
        }
    }
    sh.loop_depth--;
    free_argv(values);
    return status;
}

static int run_case(struct node *n)
{
    char *subject = expand_one(n->words->text, 0);
    int status = 0;

    if (!subject)
        return 1;
    for (const struct case_item *item = n->cases; item; item = item->next) {
        int matched = 0;

        for (const struct word *w = item->patterns; w && !matched; w = w->next) {
            char *pattern = expand_one(w->text, 1);

            if (!pattern) {
                free(subject);
                return 1;
            }
            matched = fnmatch(pattern, subject, 0) == 0;
            free(pattern);
        }
        if (matched) {
            status = item->body ? execute(item->body) : 0;
            break;
        }
    }
    free(subject);
    return status;
}

// Runs a compound command here in the shell, with its redirections in force.
static APART int run_compound(struct node *n)
{
    struct saved_fds saved = { .count = 0 };
    int status = 0;

    if (redirs_apply(n->redirs, &saved) < 0)
        return 1;
    switch (n->kind) {
    case N_GROUP:
        status = n->left ? execute(n->left) : 0;
        break;
    case N_IF: {
        sh.no_errexit++;
        int condition = execute(n->left);
        sh.no_errexit--;
        if (sh.unwind != U_NONE)
            status = condition;
        else if (condition == 0)
            status = execute(n->right);
        else
            status = n->third ? execute(n->third) : 0;
        break;
    }
    case N_WHILE:
    case N_UNTIL:
        status = run_loop(n);
        break;
    case N_FOR:
        status = run_for(n);
        break;
    case N_CASE:
        status = run_case(n);
        break;
    case N_FUNC:
        status = function_define(n);
        break;
    default:
        break;
    }
    fds_restore(&saved);
    return status;
}

// A command followed by &: started and not waited for, with nothing to read unless it says
// what.
static APART int run_background(struct node *n)
{
    struct saved_fds saved = { .count = 0 };
    struct prepared p;
    int status = 0;

    // under job control it may be brought to the foreground later, and read then
    if (!sh.monitor) {
        int null = open("/dev/null", O_RDONLY);

        if (null >= 0)
            fd_replace(&saved, 0, null);
    }
    if (n->kind == N_SIMPLE || n->kind == N_SUBSHELL) {
        prepare(n, &p);
    } else {
        // anything but a single command is for another shell to run as a whole
        memset(&p, 0, sizeof p);
        p.n = n;
        p.how = H_COMPOUND;
    }

    struct job *job = job_begin(n, 1);

    start_process(&p, &status);
    prepared_free(&p);
    fds_restore(&saved);
    return job_background(job, status);
}

static APART int run_simple(struct node *n)
{
    struct prepared p;
    int status;

    prepare(n, &p);
    status = run_prepared(&p);
    prepared_free(&p);
    return status;
}

int execute(struct node *n)
{
    int status = 0, checked = 0;

    if (!n || sh.unwind != U_NONE)
        return sh.status;
    // the interrupt key takes a shell that someone is typing at back to its prompt
    if (sh.interrupted && sh.interactive) {
        sh.unwind = U_INTERRUPT;
        return sh.status = 128 + SIGINT;
    }
    sh.line = n->line;
    switch (n->kind) {
    case N_SIMPLE:
    case N_SUBSHELL:
        status = run_simple(n);
        checked = 1;
        break;
    case N_PIPE:
        status = run_pipeline(n);
        checked = 1;
        break;
    case N_NOT:
        sh.no_errexit++;
        status = !execute(n->left);
        sh.no_errexit--;
        break;
    case N_AND:
    case N_OR:
        sh.no_errexit++;
        status = execute(n->left);
        sh.no_errexit--;
        if (sh.unwind == U_NONE && (status == 0) == (n->kind == N_AND))
            status = execute(n->right);
        break;
    case N_SEQ:
        status = execute(n->left);
        if (sh.unwind == U_NONE)
            status = execute(n->right);
        break;
    case N_BG:
        status = run_background(n->left);
        break;
    default:
        status = run_compound(n);
        break;
    }
    // an expansion or assignment that cannot be carried out ends a script
    if (sh.fatal && sh.unwind == U_NONE) {
        sh.unwind = U_EXIT;
        sh.status = 2;
    }
    if (sh.unwind == U_EXIT)
        return sh.status;
    sh.status = status;
    if (checked && status != 0 && sh.opt_errexit && !sh.no_errexit && sh.unwind == U_NONE)
        sh.unwind = U_EXIT;
    // the commands of a trap are run between one command and the next
    if (checked && sh.unwind == U_NONE) {
        traps_run();
        if (sh.unwind == U_EXIT)
            return sh.status;
    }
    return status;
}

int run_input(struct input *in)
{
    // more than 1 while reading for eval or "."
    static int depth;
    int status = sh.status;

    depth++;
    for (;;) {
        struct arena *a = arena_new();
        struct node *n = NULL;
        int parsed = parse_command(in, a, &n);

        if (sh.interrupted && sh.interactive && depth == 1 && parsed <= 0) {
            // the key was pressed while a command was being typed, which is given up
            sh.interrupted = 0;
            status = sh.status = 128 + SIGINT;
            arena_free(a);
            input_restart(in);
            write_all(2, "\n", 1);
            continue;
        }
        if (parsed < 0) {
            status = sh.status = 2;
            arena_free(a);
            // a script with a mistake in it is not run any further
            if (!sh.interactive) {
                sh.unwind = U_EXIT;
                break;
            }
            continue;
        }
        if (parsed == 0) {
            arena_free(a);
            break;
        }
        if (n)
            status = execute(n);
        arena_free(a);
        jobs_reap();
        if (sh.interactive && depth == 1) {
            if (sh.interrupted || sh.unwind == U_INTERRUPT) {
                // back to the prompt, on a line of its own after whatever was being shown
                sh.interrupted = 0;
                sh.unwind = U_NONE;
                sh.fatal = 0;
                status = sh.status = 128 + SIGINT;
                input_restart(in);
                write_all(2, "\n", 1);
            }
            traps_run();
            jobs_notify();
        }
        // at a prompt, a command that could not be carried out is given up and the next asked for
        if (sh.fatal && sh.interactive && depth == 1) {
            sh.unwind = U_NONE;
            sh.fatal = 0;
            status = sh.status;
            continue;
        }
        if (sh.unwind == U_EXIT || sh.unwind == U_RETURN || sh.unwind == U_INTERRUPT)
            break;
        // a break or continue with no loop around it means nothing
        sh.unwind = U_NONE;
    }
    depth--;
    return sh.unwind == U_EXIT ? sh.status : status;
}
