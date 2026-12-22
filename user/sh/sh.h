// The Pimix shell. Pimix has no fork(), so the shell never copies itself: programs are started
// with posix_spawn(), and what other shells do in a copy of themselves (a subshell, a command
// substitution, a compound command in the background) is done by starting another sh that
// is first told the variables and functions it would have had.

#ifndef PIMIX_SH_H
#define PIMIX_SH_H

#include <signal.h>
#include <stddef.h>
#include <sys/types.h>

// ---- memory

// Allocation that ends the shell with a message instead of returning NULL.
void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);

// A string that grows. s is always terminated.
struct buf {
    char *s;
    size_t len;
    size_t cap;
};
// Makes sure that there is room for so many more characters.
void buf_room(struct buf *b, size_t more);
void buf_putc(struct buf *b, int c);
void buf_put(struct buf *b, const char *s, size_t n);
void buf_puts(struct buf *b, const char *s);
void buf_printf(struct buf *b, const char *format, ...) __attribute__((format(printf, 2, 3)));
void buf_reset(struct buf *b);
void buf_free(struct buf *b);

// Memory for a parsed command, all freed at once.
struct arena;
struct arena *arena_new(void);
void arena_free(struct arena *a);
void *arena_alloc(struct arena *a, size_t n);
char *arena_strdup(struct arena *a, const char *s);

// ---- the parsed form of commands

// A word as it was written, quotes and all; it is expanded each time it is used.
struct word {
    struct word *next;
    char *text;
};

enum redir_op { R_IN, R_OUT, R_APPEND, R_CLOBBER, R_RDWR, R_DUP_IN, R_DUP_OUT, R_HERE };

struct redir {
    struct redir *next;
    int fd;
    enum redir_op op;
    // the file, or for the two that copy a descriptor its number or "-"
    struct word *target;
    // for R_HERE: the lines of the document, whether they are taken as they are, and
    // whether leading tabs were to be dropped (which has been done already)
    char *body;
    int literal;
    int strip_tabs;
    const char *delimiter;
};

enum node_kind {
    N_SIMPLE,   // assigns, words
    N_PIPE,     // left | right, where left may be another N_PIPE
    N_NOT,      // ! left
    N_AND,      // left && right
    N_OR,       // left || right
    N_SEQ,      // left ; right
    N_BG,       // left &
    N_GROUP,    // { left; }
    N_SUBSHELL, // ( left )
    N_IF,       // if left; then right; else third; fi
    N_WHILE,    // while left; do right; done
    N_UNTIL,
    N_FOR,      // for name in words; do left; done
    N_CASE,     // case words in cases esac
    N_FUNC,     // name() left
};

struct case_item {
    struct case_item *next;
    struct word *patterns;
    struct node *body;
};

struct node {
    enum node_kind kind;
    int line;
    struct node *left, *right, *third;
    struct word *assigns;
    struct word *words;
    struct redir *redirs;
    char *name;
    // for N_FOR: whether "in" was written; without it the loop is over the positional parameters
    int has_in;
    struct case_item *cases;
};

// ---- input and parsing

struct input;
// Commands are read from a string, or from a descriptor (which is closed with the input if
// owned). With prompts, one is written before each line is read.
struct input *input_string(const char *text);
struct input *input_fd(int fd, int owned, int prompts);
void input_free(struct input *in);
int input_line(const struct input *in);

// Parses the next complete command (up to the end of a line). Returns 1 and the command,
// which is NULL for an empty line; 0 at the end of the input; -1 after a syntax error, which
// has been reported. What it gives is in the arena.
int parse_command(struct input *in, struct arena *a, struct node **out);
// How many characters of text, which follows a "$(", come before the ")" that ends the
// command substitution; -1 after a syntax error, which has been reported.
long command_extent(const char *text);
// Writes a command back out as text that parses to the same thing.
void unparse(const struct node *n, struct buf *out);
// The same for a simple command whose words have been expanded to argv already, so that
// running the text does not expand them a second time.
void unparse_expanded(const struct node *n, char **argv, struct buf *out);

// ---- variables

#define V_EXPORT   1
#define V_READONLY 2
// exported or made read-only before it was given a value, and so still not set
#define V_NOVALUE  4

const char *var_get(const char *name);
// Returns 0, or -1 with a message if the variable may not be changed.
int var_set(const char *name, const char *value, int flags);
int var_unset(const char *name);
// Makes a variable what it was, whatever has been done to it since: value is NULL for one
// that was not set.
void var_restore(const char *name, const char *value, int flags);
int var_flags(const char *name);
void var_add_flags(const char *name, int flags);
void vars_import(char **env);
// The environment for a program; the caller frees the array but not its strings.
char **vars_environ(void);
// Calls fn for each variable in the order of their names; value is NULL for one that has
// been exported or made read-only and not yet set.
void vars_each(void (*fn)(const char *name, const char *value, int flags, void *arg), void *arg);
int is_name(const char *s);

// ---- expansion

// Expands words into the arguments they stand for, with a NULL after the last; both the
// array and its strings are the caller's to free. Returns -1 after an error, already reported.
int expand_words(const struct word *words, char ***argv, int *argc);
// Expands one word to exactly one string: no splitting into fields and no file name
// matching. With pattern set, quoted characters are escaped so that the result can be
// given to fnmatch().
char *expand_one(const char *text, int pattern);
// Expands a here-document's lines: parameters, commands and arithmetic only.
char *expand_heredoc(const char *body);
void free_argv(char **argv);
// Evaluates an arithmetic expression; returns 0, or -1 after an error, already reported.
int arith(const char *expression, long long *result);
// Adds the string to b within single quotes, so that it reads back as itself.
void quote(struct buf *b, const char *s);

// ---- execution

enum unwind { U_NONE, U_BREAK, U_CONTINUE, U_RETURN, U_EXIT, U_INTERRUPT };

struct shell {
    const char *name;          // $0
    char **params;             // $1 ..., with a NULL after the last
    int nparams;
    // whether the array and its strings were allocated for the purpose, by set
    int params_owned;
    int status;                // $?
    pid_t pid;                 // $$
    pid_t last_bg;             // $!
    int interactive;
    // set by the interrupt key at a shell that someone is typing at
    volatile sig_atomic_t interrupted;
    // whether each command line is a process group of its own that can be stopped, continued
    // and moved between the foreground and the background; the terminal that is done on, and
    // the shell's own process group
    int monitor;
    int tty_fd;
    pid_t pgid;
    int opt_errexit, opt_nounset, opt_xtrace, opt_noglob;
    // whether what is typed at a terminal can be edited, and the history used
    int opt_emacs;
    // what a break, continue, return or exit has asked for and nothing has yet acted on
    enum unwind unwind;
    int unwind_count;
    int loop_depth;
    int function_depth;
    // set while a command's failure must not end the shell under set -e
    int no_errexit;
    // an expansion failed in a way that must end a script
    int fatal;
    // how many command substitutions have been run, and the status of the last
    unsigned substitutions;
    int substitution_status;
    int line;
};
extern struct shell sh;

int execute(struct node *n);
// Whether there is too little left of the stack for one more function or file to be run within
// those that are running.
int too_deep(void);
// What to say of an error that kept a program from being started.
const char *spawn_error(int err);
// Parses and runs everything an input holds; returns the last status.
int run_input(struct input *in);
// Runs text as a subshell would and returns what it wrote, without the newlines at its end.
// Aliases are put in place in the text only if it was not parsed as it was read.
char *command_output(const char *text, int unparsed);
// The definitions of every function, as text.
void functions_text(struct buf *out);
int function_exists(const char *name);
void functions_each(void (*fn)(const char *name, void *arg), void *arg);
// Has the function that is running keep the variable as it is now and put it back when the
// function returns. Returns -1 if no function is running.
int local_save(const char *name);
int function_unset(const char *name);

typedef int (*builtin_fn)(int argc, char **argv);
int b_trap(int argc, char **argv);
int b_jobs(int argc, char **argv);
int b_fg(int argc, char **argv);
int b_bg(int argc, char **argv);
int b_wait(int argc, char **argv);
int b_kill(int argc, char **argv);
int b_history(int argc, char **argv);
int b_alias(int argc, char **argv);
int b_unalias(int argc, char **argv);

// ---- aliases

// The text an alias stands for, or NULL if there is no alias by that name.
const char *alias_get(const char *name);
void aliases_each(void (*fn)(const char *name, void *arg), void *arg);
// alias commands that define every alias again.
void aliases_text(struct buf *out);

// ---- signals

// Sets up what signals do to the shell, and job control if someone is typing at it.
void signals_init(void);
// Runs the commands set by trap for the signals that have arrived.
void traps_run(void);
// A signal that has arrived and has commands waiting to be run for it, or 0.
int trap_waiting(void);
// Runs the commands set by trap for when the shell ends.
void trap_exit_run(void);
// What is done about the jobs that are left when the shell ends.
void jobs_exit(void);
builtin_fn builtin_find(const char *name, int *special);
// The builtins one at a time, from 0 until NULL.
const char *builtin_name(unsigned i);
// Finds a program as the PATH says; the caller frees the result. NULL with errno set if
// there is none, EACCES if only files that may not be run were found.
char *path_search(const char *name);

void warn(const char *format, ...) __attribute__((format(printf, 1, 2)));
void fatal(const char *format, ...) __attribute__((format(printf, 1, 2), noreturn));
// Writes all of a buffer to a descriptor; returns -1 on failure.
int write_all(int fd, const char *s, size_t n);
// The path of the shell's own program, to run for a subshell.
const char *self_path(void);

#endif
