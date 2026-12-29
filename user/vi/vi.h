// What the parts of vi share.

#ifndef VI_H
#define VI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KEY_CTRL(c) ((c) & 0x1f)
#define ESC 0x1b
#define LINE_MAX_TYPED 512

// ---- text.c: the text, what is kept beside it, and undo

// The text always ends with a newline, so an empty file is held as one empty line.
extern size_t text_len;
extern size_t text_lines;
// there are no lines at all, which one empty line would otherwise look like
extern bool text_none;
extern bool text_changed;

// Places in the text that move with it as it is changed: a to z, and these.
enum {
    MARK_CONTEXT = 26,  // where the last long movement began
    MARK_TOP,           // the line at the top of the screen
    MARK_INSERT,        // where the present insertion began
    MARK_NEXT,          // the line a :g or :s goes on with
    MARK_LAST,          // the end of its range
    MARK_LINE,          // the line that U puts back
    MARK_AT,            // the cursor, while a command changes text around it
    MARKS,
};
#define NOWHERE ((size_t)-1)
extern size_t marks[MARKS];

// Pieces of memory that grow, kept in the same block as the text.
enum {
    KEEP_UNDO,
    KEEP_REDO,
    KEEP_KEYS,       // the keys of the present command
    KEEP_KEYS_2,     // and of the last that made a change; the two change places
    KEEP_REPLACED,   // what R has written over
    KEEP_LINE,       // the line that U puts back
    KEEP_WORK,       // what a command puts together
    KEEP_COMMANDS,   // the : lines typed before
    KEEP_SEARCHES,   // the / and ? lines typed before
    KEEP_REGISTER,   // a to z, and the one without a name
    KEPT = KEEP_REGISTER + 27,
};
size_t keep_len(int k);
char *keep_data(int k);
bool keep_add(int k, const char *s, size_t n);
bool keep_add_text(int k, size_t from, size_t to);
void keep_cut(int k, size_t len);

bool text_start(void);
void text_reset(void);
int text_at(size_t pos);
// The bytes that lie together from pos on, or up to pos.
const char *text_from(size_t pos, size_t *n);
const char *text_before(size_t pos, size_t *n);
bool text_insert(size_t pos, const char *s, size_t n);
bool text_insert_kept(size_t pos, int k, size_t from, size_t n);
bool text_delete(size_t from, size_t to);
// Reads a file into the text at pos; the number of bytes, or -1 with errno set.
long text_read(size_t pos, int fd);
size_t text_room(void);

size_t line_start(size_t pos);
size_t line_end(size_t pos);   // where its newline is
size_t line_next(size_t pos);  // the start of the one after, or text_len
size_t line_number(size_t pos);
size_t line_at(size_t number);  // from 1; the last if there are fewer

size_t next_char(size_t pos);
size_t prev_char(size_t pos);
int char_at(size_t pos, size_t *len);  // -1 if the byte there is not part of a UTF-8 character

// Begins what one undo takes back, after which the cursor is where it is now.
void undo_group(size_t cursor);
void undo_from(size_t cursor);
bool undo_step(bool redo, size_t *cursor);
extern bool undo_lost;

// ---- regex.c

#define GROUPS 10

struct match {
    size_t from[GROUPS], to[GROUPS];
};
// NULL, or what is wrong with the pattern.
const char *regex_compile(const char *pattern, bool any_case);
// The first match in the line from line to end that begins at from or later.
bool regex_find(size_t line, size_t end, size_t from, struct match *m);
extern bool regex_gave_up;  // it would have taken too long, or too much of the stack
extern int regex_deepest;

// ---- screen.c: the terminal and what it shows

enum {
    KEY_UP = 0x100,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_HOME,
    KEY_END,
    KEY_PAGE_UP,
    KEY_PAGE_DOWN,
    KEY_INSERT,
    KEY_DELETE,
    KEY_WORD_LEFT,
    KEY_WORD_RIGHT,
    KEY_NONE,
};

extern int rows, cols;       // of text; the status line is below them
extern size_t cursor;
extern size_t want_col;      // the column that j and k keep to
#define COL_END ((size_t)-1)
enum { MODE_COMMAND, MODE_INSERT, MODE_REPLACE };
extern int mode;

bool screen_start(void);
void screen_suspend(void);   // gives the terminal back as it was
void screen_resume(void);
void screen_stop(void);
void screen_redraw(void);    // everything is to be drawn again
void screen_refresh(void);
void screen_out(const char *s, size_t n);
void screen_flush(void);
void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
void complain(const char *format, ...) __attribute__((format(printf, 1, 2)));
extern bool failed;          // the last command could not be done
void beep(void);
// The column a character begins in, and the one the cursor is shown in when it is on it.
size_t column_of(size_t pos);
size_t cursor_column(size_t pos);
size_t pos_in_column(size_t line, size_t col, bool insert);
size_t rows_of(size_t line);
// The top line is chosen so that the cursor's is on a row: 0 the first, -1 the middle, -2 the last.
void scroll_cursor_to(int row);
bool scroll_lines(long n);   // the text by lines, taking the cursor along if it must
int screen_lines(void);      // how many lines are shown whole
size_t screen_line(int n);   // the n-th of them, from 0
void screen_match(size_t pos);

int read_key(void);          // the next key from the keyboard or from what is being repeated
bool keys_waiting(void);
// Has read_key give keys that were kept, n times over.
bool keys_repeat(int k, size_t from, size_t to, unsigned times);
void keys_stop(void);
void keys_put_back(int key);
bool keys_repeating(void);
// Where the next key will be kept or is taken from.
void keys_place(int *k, size_t *at);
extern bool keys_keep;       // whether read_key adds each key to KEEP_KEYS
extern int keys_kept;        // which of the two it adds them to
// Has the user type a line at the bottom of the screen; false if it was left with Esc.
bool read_line(const char *prompt, char *line, size_t size, int history);
void press_enter(void);

// ---- command.c: the commands of one or a few keys

void command_run(void);
void set_cursor(size_t pos);     // and the column that j and k keep to
void cursor_onto_text(void);     // off the newline, unless the line is empty
size_t indent_end(size_t line);  // the first character that is not a blank
void remember_place(void);

extern char last_pattern[LINE_MAX_TYPED];
// Makes a pattern the one to search for; the last again if it is empty.
bool use_pattern(const char *pattern);
bool find_pattern(bool forward, size_t from, size_t *found);

int register_named(int name);    // -1 if there is no such register
bool register_set(int name, size_t from, size_t to, bool lines);
bool register_put(int name, bool before, bool as_lines, size_t count);
bool shift_lines(size_t from, size_t to, int by);
bool join_lines(size_t at, size_t count, bool space);
void forget_line(void);          // U has nothing to put back

// ---- ex.c: the commands that begin with a colon

struct options {
    bool autoindent, expandtab, ignorecase, smartcase, list, number, readonly, showmatch, wrapscan;
    int shiftwidth, tabstop;
};
extern struct options opt;
extern bool finished;
extern int exit_code;

void ex_start(int argc, char **argv, bool readonly);
void ex_open_first(void);
void ex_settings(void);
void ex_line(const char *line);
void ex_prompt(const char *start);
void ex_filter(size_t from, size_t to, const char *command);
void ex_status(void);
void ex_write_quit(void);
void ex_other_file(void);
bool ex_repeat_substitute(void);
extern char *file_name;

#endif
