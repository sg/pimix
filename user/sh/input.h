#ifndef PIMIX_SH_INPUT_H
#define PIMIX_SH_INPUT_H

#include "sh.h"

// Collects every character read while it is in place, for text that has to be kept as it
// was written while it is also being parsed.
struct recorder {
    struct recorder *next;
    struct buf text;
};

struct input {
    // a string, or else a descriptor
    const char *text;
    size_t pos;
    int fd;
    int owned;
    int prompts;
    char data[256];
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
};

// The next character, or -1 at the end.
int input_getc(struct input *in);
void input_ungetc(struct input *in, int c);
void input_record(struct input *in, struct recorder *r);
void input_record_end(struct input *in, struct recorder *r);
// Throws away the rest of the line, or of a string, after a syntax error.
void input_skip_line(struct input *in);

#endif
