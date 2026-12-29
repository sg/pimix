#ifndef PIMIX_SH_EDIT_H
#define PIMIX_SH_EDIT_H

#include <stddef.h>

#include "sh.h"

// ---- the line editor

// Whether lines read from fd can be edited as they are typed: a terminal, with set -o emacs.
int edit_usable(int fd);
// Writes the prompt and reads a line typed at the terminal fd, which can be edited with the
// cursor keys and Tab and taken from the history. The line is put in *line with a newline at
// its end; adding it to the history is left to the caller. Returns 1, 0 at the end of the input
// (Ctrl-D on an empty line), -1 with errno set (EINTR after the interrupt key), or -2 if the
// terminal cannot be put in raw mode.
int edit_line(int fd, const char *prompt, struct buf *line);

// ---- the history: the lines typed at the editor, oldest first

// Reads $HISTFILE the first time, so that a shell that never edits a line never reads it.
void history_load(void);
int history_count(void);
const char *history_get(int i);
// Adds a line, without its newline, here and to the end of $HISTFILE; a line that is blank,
// begins with a space or repeats the one before is left out.
void history_add(const char *line);

// ---- Tab completion

// What the word before the cursor could be completed to.
struct completion {
    // sorted and without repeats; a directory's name ends in '/'
    char **names;
    size_t count;
    // where in the line the part that the names replace begins
    size_t start;
    // the quote that is open at the cursor, or 0, and whether it opened within that part, so
    // that it has to be written again with what replaces it
    char quote;
    int quote_in_part;
    // whether the only name is followed by a space
    int space_after;
};

void completion_find(const char *line, size_t pos, struct completion *c);
void completion_free(struct completion *c);
// The text to put in place of the part being completed: the only name, or the beginning that
// all of them share, quoted to suit where it goes.
void completion_text(const struct completion *c, struct buf *out);

#endif
