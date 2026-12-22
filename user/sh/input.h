#ifndef PIMIX_SH_INPUT_H
#define PIMIX_SH_INPUT_H

#include "sh.h"

// Collects every character read while it is in place, for text that has to be kept as it
// was written while it is also being parsed.
struct recorder {
    struct recorder *next;
    struct buf text;
};

// The text of an alias, read in place of the word that named it.
struct alias_text {
    struct alias_text *next;
    char *name;
    char *text;
    size_t pos;
    // all of it has been read; it is let go once a token is begun after it, so that the word
    // it ended with is still known to have come from it
    int done;
    // it ends with a blank, so the word after it is looked at as an alias too
    int blank;
    // what had been put back with input_ungetc when it was put in, to be read after it
    int pushed[4];
    int npushed;
};

struct input {
    // a string, or else a descriptor
    const char *text;
    size_t pos;
    int fd;
    int owned;
    int prompts;
    char data[256];
    // the last line from the line editor, which is read in place of data, and can be longer
    struct buf edited;
    int from_editor;
    size_t at, count, chunk;
    int eof;
    // the next read starts a line, and so is preceded by a prompt
    int line_start;
    // the line being read goes on with a command that an earlier line began
    int continued;
    int line;
    int pushed[4];
    int npushed;
    struct recorder *recorders;
    // the aliases being read, the one put in last first
    struct alias_text *aliases;
    // the text was written by the shell itself, which put its aliases in place when it first
    // read it, so it has none to put in now
    int no_aliases;
    // the token begun last follows an alias that ended with a blank
    int after_blank;
};

// The next character, or -1 at the end.
int input_getc(struct input *in);
void input_ungetc(struct input *in, int c);
void input_record(struct input *in, struct recorder *r);
void input_record_end(struct input *in, struct recorder *r);
// read() for what someone is typing: it fails with EINTR if the interrupt key was pressed,
// or a signal with a trap arrived, even a moment before it was called.
ssize_t read_typed(int fd, void *buf, size_t n);
// For the handler of a signal that ends such a read; it does not return if one is under way.
void input_signal(void);
// Makes input that someone is typing ready for a new command after the interrupt key cut
// the last one short.
void input_restart(struct input *in);
// Throws away the rest of the line, or of a string, after a syntax error.
void input_skip_line(struct input *in);
// Has the text of an alias read next, in place of the word that named it, which has just been read.
void input_push_alias(struct input *in, const char *name, const char *text);
// Whether the word just read came from the text of the alias, or the alias's text is still being
// read, either of which keeps the alias from being put in again.
int input_alias_active(const struct input *in, const char *name);
// Lets go of the aliases that have all been read; called once the first character of each
// token has been read.
void input_alias_settle(struct input *in);

#endif
