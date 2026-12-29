// Where commands are read from, one character at a time.

#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "edit.h"
#include "input.h"
#include "sh.h"

struct input *input_string(const char *text)
{
    struct input *in = xmalloc(sizeof *in);

    memset(in, 0, sizeof *in);
    in->text = text;
    in->fd = -1;
    in->line = 1;
    return in;
}

struct input *input_fd(int fd, int owned, int prompts)
{
    struct input *in = xmalloc(sizeof *in);

    memset(in, 0, sizeof *in);
    in->fd = fd;
    in->owned = owned;
    in->prompts = prompts;
    in->line = 1;
    in->line_start = 1;
    // A descriptor that the shell was given is shared with the programs it starts, which
    // must find there whatever follows the command that started them; so no more is taken
    // from it than is needed. A terminal gives a line at a time anyway.
    in->chunk = owned || isatty(fd) ? sizeof in->data : 1;
    return in;
}

static void drop_aliases(struct input *in)
{
    while (in->aliases) {
        struct alias_text *t = in->aliases;

        in->aliases = t->next;
        free(t->name);
        free(t->text);
        free(t);
    }
}

void input_free(struct input *in)
{
    if (in && in->owned)
        close(in->fd);
    if (in) {
        buf_free(&in->edited);
        drop_aliases(in);
    }
    free(in);
}

int input_line(const struct input *in)
{
    return in->line;
}

static sigjmp_buf read_escape;
static volatile sig_atomic_t reading;

void input_signal(void)
{
    if (reading) {
        reading = 0;
        siglongjmp(read_escape, 1);
    }
}

ssize_t read_typed(int fd, void *buf, size_t n)
{
    // A signal that arrives just before the read begins would otherwise not be acted on until
    // something was typed, so its handler brings the shell back to here instead.
    if (sigsetjmp(read_escape, 1)) {
        errno = EINTR;
        return -1;
    }
    reading = 1;
    if (sh.interrupted) {
        reading = 0;
        errno = EINTR;
        return -1;
    }

    ssize_t got = read(fd, buf, n);

    // a program that was killed, such as ssh, can have left the terminal so that a read does not wait
    if (got < 0 && errno == EAGAIN) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
        got = read(fd, buf, n);
    }

    int err = errno;

    reading = 0;
    errno = err;
    return got;
}

#define ESCAPE 033
// where \w goes until the variables have been expanded, so that a directory's name is not expanded
#define DIRECTORY_MARK 1

// Replaces the backslash sequences in a prompt: \e and \033 are the escape character, \w marks where
// the directory goes, and \[ and \] are taken out, as the line editor sees what takes no room.
static char *prompt_sequences(const char *text)
{
    struct buf out = { 0 };

    buf_reset(&out);
    while (*text) {
        if (text[0] != '\\' || !text[1]) {
            buf_putc(&out, *text++);
        } else if (text[1] == 'e') {
            buf_putc(&out, ESCAPE);
            text += 2;
        } else if (!strncmp(text + 1, "033", 3)) {
            buf_putc(&out, ESCAPE);
            text += 4;
        } else if (text[1] == 'w') {
            buf_putc(&out, DIRECTORY_MARK);
            text += 2;
        } else if (text[1] == '[' || text[1] == ']') {
            text += 2;
        } else {
            buf_putc(&out, *text++);
            buf_putc(&out, *text++);
        }
    }
    return out.s;
}

static void add_directory(struct buf *out)
{
    const char *pwd = var_get("PWD"), *home = var_get("HOME");
    size_t len = home ? strlen(home) : 0;

    if (!pwd)
        return;
    if (len > 1 && !strncmp(pwd, home, len) && (!pwd[len] || pwd[len] == '/')) {
        buf_putc(out, '~');
        pwd += len;
    }
    buf_puts(out, pwd);
}

static char *prompt_text(struct input *in)
{
    const char *text = var_get(in->continued ? "PS2" : "PS1"), *term = var_get("TERM");
    int fatal = sh.fatal, dumb = term && !strcmp(term, "dumb");
    struct buf out = { 0 };

    if (!text)
        return xstrdup("");
    // variables in a prompt are expanded each time, so that PS1='$PWD # ' follows cd
    char *marked = prompt_sequences(text), *expanded = expand_heredoc(marked);

    sh.fatal = fatal;
    buf_reset(&out);
    for (const char *p = expanded ? expanded : marked; *p; p++) {
        if (*p == DIRECTORY_MARK) {
            add_directory(&out);
        } else if (dumb && p[0] == ESCAPE && p[1] == '[') {
            // a dumb terminal would show the sequence, which ends with its first letter
            for (p += 2; *p && !(*p >= '@' && *p <= '~'); p++)
                ;
            if (!*p)
                break;
        } else {
            buf_putc(&out, *p);
        }
    }
    free(expanded);
    free(marked);
    return out.s;
}

// Reads a line with the line editor; 0 if the terminal cannot be used for that.
static int read_edited(struct input *in)
{
    traps_run();

    char *prompt = prompt_text(in);
    int got;

    buf_reset(&in->edited);
    got = edit_line(in->fd, prompt, &in->edited);
    free(prompt);
    if (got == -2)
        return 0;
    if (got > 0) {
        char *newline = in->edited.s + in->edited.len - 1;

        *newline = 0;
        history_add(in->edited.s);
        *newline = '\n';
    }
    in->from_editor = 1;
    in->at = 0;
    in->count = got > 0 ? in->edited.len : 0;
    if (got <= 0)
        in->eof = 1;
    return 1;
}

static void read_more(struct input *in)
{
    ssize_t got;

    in->from_editor = 0;
    if (in->prompts && in->line_start) {
        if (edit_usable(in->fd) && read_edited(in))
            return;
        char *prompt = prompt_text(in);

        write_all(2, prompt, strlen(prompt));
        free(prompt);
    }
    for (;;) {
        // what a signal asked for while the last command ran is done before waiting
        if (in->prompts)
            traps_run();
        got = in->prompts ? read_typed(in->fd, in->data, in->chunk) : read(in->fd, in->data, in->chunk);
        if (got >= 0 || errno != EINTR)
            break;
        // the interrupt key gives up what was being typed, as if the input had ended;
        // any other signal has its trap run and the read goes on
        if (sh.interrupted && in->prompts)
            break;
        traps_run();
    }
    in->at = 0;
    in->count = got > 0 ? (size_t)got : 0;
    if (got <= 0)
        in->eof = 1;
}

// The next character of the aliases being read, or -1 when they have all been read.
static int alias_getc(struct input *in)
{
    for (struct alias_text *t = in->aliases; t; t = t->next) {
        if (t->done)
            continue;
        if (t->text[t->pos])
            return (unsigned char)t->text[t->pos++];
        t->done = 1;
        // what was put back after the alias's name comes after its text
        if (t->npushed) {
            memcpy(in->pushed, t->pushed, sizeof t->pushed);
            in->npushed = t->npushed;
            t->npushed = 0;
            return in->pushed[--in->npushed];
        }
    }
    return -1;
}

int input_getc(struct input *in)
{
    int c;

    if (in->npushed) {
        c = in->pushed[--in->npushed];
    } else if ((c = alias_getc(in)) >= 0) {
        ;
    } else if (in->text) {
        c = in->text[in->pos] ? (unsigned char)in->text[in->pos++] : -1;
    } else {
        if (in->at == in->count && !in->eof)
            read_more(in);

        const char *from = in->from_editor ? in->edited.s : in->data;

        c = in->at < in->count ? (unsigned char)from[in->at++] : -1;
        in->line_start = c == '\n';
    }
    if (c == '\n')
        in->line++;
    if (c >= 0)
        for (struct recorder *r = in->recorders; r; r = r->next)
            buf_putc(&r->text, c);
    return c;
}

void input_ungetc(struct input *in, int c)
{
    if (c < 0)
        return;
    if (c == '\n')
        in->line--;
    in->pushed[in->npushed++] = c;
    for (struct recorder *r = in->recorders; r; r = r->next)
        if (r->text.len)
            r->text.s[--r->text.len] = 0;
}

void input_record(struct input *in, struct recorder *r)
{
    memset(r, 0, sizeof *r);
    r->next = in->recorders;
    in->recorders = r;
}

void input_record_end(struct input *in, struct recorder *r)
{
    in->recorders = r->next;
}

void input_push_alias(struct input *in, const char *name, const char *text)
{
    struct alias_text *t = xmalloc(sizeof *t);
    size_t n = strlen(name), len = strlen(text);

    t->name = xstrdup(name);
    t->text = xstrdup(text);
    t->pos = 0;
    t->done = 0;
    t->blank = len && (text[len - 1] == ' ' || text[len - 1] == '\t');
    memcpy(t->pushed, in->pushed, sizeof t->pushed);
    t->npushed = in->npushed;
    in->npushed = 0;
    t->next = in->aliases;
    in->aliases = t;
    // what is recorded, the text of a $(...), has the alias's text in place of its name, so
    // that what reads that again need not know the alias
    for (struct recorder *r = in->recorders; r; r = r->next)
        if (r->text.len >= n && memcmp(r->text.s + r->text.len - n, name, n) == 0)
            r->text.s[r->text.len -= n] = 0;
}

int input_alias_active(const struct input *in, const char *name)
{
    for (const struct alias_text *t = in->aliases; t; t = t->next)
        if (strcmp(t->name, name) == 0)
            return 1;
    return 0;
}

void input_alias_settle(struct input *in)
{
    in->after_blank = 0;
    while (in->aliases && in->aliases->done) {
        struct alias_text *t = in->aliases;

        in->after_blank |= t->blank;
        in->aliases = t->next;
        free(t->name);
        free(t->text);
        free(t);
    }
}

void input_restart(struct input *in)
{
    drop_aliases(in);
    if (in->text || !in->prompts)
        return;
    in->eof = 0;
    in->at = in->count = 0;
    in->npushed = 0;
    in->line_start = 1;
    in->continued = 0;
}

void input_skip_line(struct input *in)
{
    int c;

    if (in->text) {
        in->pos = strlen(in->text);
        in->npushed = 0;
        drop_aliases(in);
        return;
    }
    do
        c = input_getc(in);
    while (c >= 0 && c != '\n');
}
