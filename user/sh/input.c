// Where commands are read from, one character at a time.

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

void input_free(struct input *in)
{
    if (in && in->owned)
        close(in->fd);
    free(in);
}

int input_line(const struct input *in)
{
    return in->line;
}

static void prompt(struct input *in)
{
    const char *text = var_get(in->continued ? "PS2" : "PS1");
    int fatal = sh.fatal;

    if (!text)
        return;
    // variables in a prompt are expanded each time, so that PS1='$PWD # ' follows cd
    char *expanded = expand_heredoc(text);

    sh.fatal = fatal;
    if (expanded)
        text = expanded;
    write_all(2, text, strlen(text));
    free(expanded);
}

int input_getc(struct input *in)
{
    int c;

    if (in->npushed) {
        c = in->pushed[--in->npushed];
    } else if (in->text) {
        c = in->text[in->pos] ? (unsigned char)in->text[in->pos++] : -1;
    } else {
        if (in->at == in->count && !in->eof) {
            ssize_t got;

            if (in->prompts && in->line_start)
                prompt(in);
            do
                got = read(in->fd, in->data, in->chunk);
            while (got < 0 && errno == EINTR);
            in->at = 0;
            in->count = got > 0 ? (size_t)got : 0;
            if (got <= 0)
                in->eof = 1;
        }
        c = in->at < in->count ? (unsigned char)in->data[in->at++] : -1;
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

void input_skip_line(struct input *in)
{
    int c;

    if (in->text) {
        in->pos = strlen(in->text);
        in->npushed = 0;
        return;
    }
    do
        c = input_getc(in);
    while (c >= 0 && c != '\n');
}
