// The commands that begin with a colon, and what they do with files and with other programs.

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "vi.h"

extern char **environ;

struct options opt = { .shiftwidth = 8, .tabstop = 8, .wrapscan = true };
bool finished;
int exit_code;
char *file_name;

static char *other_name;
static size_t other_line;
static char **files;
static int nfiles, file_now;
static bool always_readonly, told_of_files;

// the file as it was when it was read or written, to see whether another program has changed it
static struct stat file_was;
static bool file_known;

static char last_shell[LINE_MAX_TYPED];
static char sub_pattern[LINE_MAX_TYPED], sub_with[LINE_MAX_TYPED];

// ---- files

static void set_name(char **name, const char *to)
{
    char *copy = to ? strdup(to) : NULL;

    free(*name);
    *name = copy;
}

static bool open_file(const char *name)
{
    struct stat st;
    long got = 0;
    int fd;

    text_reset();
    set_cursor(0);
    screen_redraw();
    file_known = false;
    opt.readonly = always_readonly;
    fd = open(name, O_RDONLY);
    if (fd < 0 && errno == ENOENT) {
        set_name(&file_name, name);
        say("\"%s\" is a new file", name);
        return true;
    }
    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
        close(fd);
        fd = -1;
        errno = EISDIR;
    }
    if (fd >= 0)
        got = text_read(0, fd);
    if (fd < 0 || got < 0) {
        // without a name it is not written over what could not be read
        int err = errno;

        if (fd >= 0)
            close(fd);
        text_reset();
        set_name(&file_name, NULL);
        if (err == ENOMEM)
            complain("%s is too big: %u KB, room for %u KB", name, (unsigned)((st.st_size + 1023) / 1024), (unsigned)(text_room() / 1024));
        else
            complain("%s: %s", name, strerror(err));
        return false;
    }
    close(fd);
    file_was = st;
    file_known = true;
    if (access(name, W_OK) < 0)
        opt.readonly = true;
    set_name(&file_name, name);

    bool cut_off = got && text_at((size_t)got - 1) != '\n';

    // the newline that stood for an empty text is one too many, unless the file has none at its end
    if (got && !cut_off)
        text_delete((size_t)got, (size_t)got + 1);
    text_changed = false;
    set_cursor(indent_end(0));
    cursor_onto_text();
    say("\"%s\" %u line%s, %ld byte%s%s%s", name, (unsigned)(got ? text_lines : 0), got && text_lines == 1 ? "" : "s", got,
        got == 1 ? "" : "s", cut_off ? ", no newline at the end" : "", opt.readonly ? " [read only]" : "");
    return true;
}

static int write_text(int fd, size_t from, size_t to)
{
    while (from < to) {
        size_t n;
        const char *s = text_from(from, &n);
        ssize_t done;

        if (n > to - from)
            n = to - from;
        done = write(fd, s, n);
        if (done < 0 && errno == EINTR)
            continue;
        if (done <= 0)
            return done < 0 ? errno : ENOSPC;
        from += (size_t)done;
    }
    return 0;
}

// Follows links to the file that is to be replaced, as replacing a link would leave the file.
static bool real_name(const char *name, char *path)
{
    struct stat st;

    if (strlen(name) >= PATH_MAX)
        return false;
    strcpy(path, name);
    for (int i = 0; i < 8; i++) {
        char to[PATH_MAX], *slash = strrchr(path, '/');
        ssize_t n;
        size_t dir = slash ? (size_t)(slash - path) + 1 : 0;

        if (lstat(path, &st) < 0 || !S_ISLNK(st.st_mode))
            return true;
        n = readlink(path, to, sizeof to - 1);
        if (n <= 0)
            return false;
        to[n] = '\0';
        if (*to == '/')
            dir = 0;
        if (dir + (size_t)n >= PATH_MAX)
            return false;
        strcpy(path + dir, to);
    }
    return false;
}

// Writes text beside a file and then has it take the file's place, so that one that fails
// partway leaves the old file whole. -1 if it cannot be done like that, or an error.
static int write_beside(const char *name, const struct stat *st, size_t from, size_t to)
{
    char path[PATH_MAX], beside[PATH_MAX];
    int fd, err;

    if (!real_name(name, path) || snprintf(beside, sizeof beside, "%s.~tmp", path) >= (int)sizeof beside)
        return -1;
    unlink(beside);
    fd = open(beside, O_WRONLY | O_CREAT | O_EXCL, st ? st->st_mode & 0777 : 0666);
    if (fd < 0)
        return errno == ENOSPC ? errno : -1;
    if (st) {
        struct stat made;

        if (fstat(fd, &made) < 0 || ((made.st_uid != st->st_uid || made.st_gid != st->st_gid) && fchown(fd, st->st_uid, st->st_gid) < 0)) {
            close(fd);
            unlink(beside);
            return -1;
        }
        if ((made.st_mode & 07777) != (st->st_mode & 07777))
            fchmod(fd, st->st_mode & 07777);
    }
    err = write_text(fd, from, to);
    // a file system without a journal could otherwise come to have the name before the text
    if (!err && fsync(fd) < 0 && errno != EINVAL)
        err = errno;
    if (close(fd) < 0 && !err)
        err = errno;
    if (!err && rename(beside, path) < 0)
        err = errno;
    if (err)
        unlink(beside);
    return err;
}

static bool write_file(const char *name, size_t from, size_t to, bool add, bool force)
{
    bool whole = from == 0 && to == text_len, same, there;
    struct stat st;
    int err = -1, fd;

    if (!name)
        name = file_name;
    if (!name) {
        complain("There is no file name: use :w NAME");
        return false;
    }
    same = file_name && strcmp(name, file_name) == 0;
    there = stat(name, &st) == 0;
    if (there && S_ISDIR(st.st_mode)) {
        complain("%s is a directory", name);
        return false;
    }
    if (!force && !add) {
        if (same && opt.readonly) {
            complain("It is read only (:w! may write it)");
            return false;
        }
        if (same && !whole) {
            complain("That is only a part (:w! writes it)");
            return false;
        }
        if (same && there && file_known &&
            (st.st_mtime != file_was.st_mtime || st.st_size != file_was.st_size || st.st_ino != file_was.st_ino)) {
            complain("Changed by another program (:w! writes)");
            return false;
        }
        if (there && (!same || !file_known) && S_ISREG(st.st_mode)) {
            complain("%s exists (:w! writes over it)", name);
            return false;
        }
    }
    // no lines at all, rather than one that is empty
    if (text_none)
        to = from;
    if (!add && (!there || (S_ISREG(st.st_mode) && st.st_nlink == 1)))
        err = write_beside(name, there ? &st : NULL, from, to);
    if (err < 0) {
        fd = open(name, O_WRONLY | O_CREAT | (add ? O_APPEND : 0), 0666);
        if (fd < 0) {
            err = errno;
        } else {
            err = write_text(fd, from, to);
            if (!err && !add && (!there || S_ISREG(st.st_mode)) && ftruncate(fd, (off_t)(to - from)) < 0)
                err = errno;
            if (close(fd) < 0 && !err)
                err = errno;
        }
    }
    if (err) {
        complain("Not written: %s: %s", name, strerror(err));
        return false;
    }
    if (!file_name) {
        set_name(&file_name, name);
        same = true;
    }
    if (same && !add) {
        file_known = stat(name, &file_was) == 0;
        if (whole)
            text_changed = false;
    }

    size_t lines = to > from ? line_number(to - 1) - line_number(from) + 1 : 0;

    say("\"%s\" %u line%s, %u byte%s written", name, (unsigned)lines, lines == 1 ? "" : "s", (unsigned)(to - from), to - from == 1 ? "" : "s");
    return true;
}

static bool may_leave(bool force)
{
    if (!text_changed || force)
        return true;
    complain("Changes are not written (! drops them)");
    return false;
}

static bool edit_file(const char *name, bool force)
{
    size_t line = line_number(cursor);
    bool same = file_name && strcmp(name, file_name) == 0;
    char copy[PATH_MAX];

    if (!may_leave(force))
        return false;
    if (strlen(name) >= sizeof copy) {
        complain("The name is too long");
        return false;
    }
    strcpy(copy, name);
    if (!same && file_name) {
        size_t back = other_name && strcmp(name, other_name) == 0 ? other_line : 1;

        set_name(&other_name, file_name);
        other_line = line;
        line = back;
    } else if (!same) {
        line = 1;
    }
    if (!open_file(copy))
        return false;
    set_cursor(indent_end(line_at(line)));
    cursor_onto_text();
    return true;
}

static bool go_to_file(int n, bool force)
{
    if (n < 0 || n >= nfiles) {
        complain(n < 0 ? "This is the first file" : "This is the last file");
        return false;
    }
    if (!may_leave(force))
        return false;
    file_now = n;
    told_of_files = false;
    return edit_file(files[n], true);
}

void ex_other_file(void)
{
    if (!other_name)
        complain("There is no other file");
    else
        edit_file(other_name, false);
}

static bool leave(bool force)
{
    if (!may_leave(force))
        return false;
    if (!force && !told_of_files && file_now + 1 < nfiles) {
        complain("%d more to edit (:n, or :q again)", nfiles - file_now - 1);
        told_of_files = true;
        return false;
    }
    finished = true;
    return true;
}

void ex_write_quit(void)
{
    if (!text_changed || write_file(NULL, 0, text_len, false, false))
        leave(false);
}

void ex_status(void)
{
    size_t line = line_number(cursor);

    say("\"%s\"%s%s line %u of %u, %u bytes", file_name ? file_name : "No name", text_changed ? " changed," : "",
        opt.readonly ? " read only," : "", (unsigned)line, (unsigned)(text_none ? 0 : text_lines), (unsigned)(text_none ? 0 : text_len));
}

// ---- other programs

// Runs a command with the shell and waits for it, unless pid is given; its status, or -1.
static int shell(const char *command, int in, int out, pid_t *started)
{
    char *argv[] = { "sh", "-c", (char *)command, NULL };
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    sigset_t all;
    pid_t pid;
    int err, status = 0;

    if (!command)
        argv[1] = NULL;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attr);
    sigemptyset(&all);
    sigaddset(&all, SIGINT);
    sigaddset(&all, SIGQUIT);
    posix_spawnattr_setsigdefault(&attr, &all);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);
    if (in >= 0)
        posix_spawn_file_actions_adddup2(&actions, in, 0);
    if (out >= 0) {
        posix_spawn_file_actions_adddup2(&actions, out, 1);
        posix_spawn_file_actions_adddup2(&actions, out, 2);
    }
    err = posix_spawn(&pid, "/bin/sh", &actions, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (err) {
        complain("sh: %s", strerror(err));
        return -1;
    }
    if (started) {
        *started = pid;
        return 0;
    }
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    return status;
}

// Ctrl-C at the terminal is for the command, not for the editor.
static void leave_signals(bool alone)
{
    signal(SIGINT, alone ? SIG_IGN : SIG_DFL);
    signal(SIGQUIT, alone ? SIG_IGN : SIG_DFL);
}

static int status_of(int status)
{
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

// Shows a command's output on the screen that the editor otherwise has.
static void run_shown(const char *command, int in)
{
    int status;

    leave_signals(true);
    screen_suspend();
    write(1, "\n", 1);
    status = shell(command, in, -1, NULL);
    if (command) {
        if (status > 0) {
            char text[32];

            write(1, text, (size_t)snprintf(text, sizeof text, "\nexit status %d", status_of(status)));
        }
        press_enter();
    }
    screen_resume();
    leave_signals(false);
}

static int part_file(size_t from, size_t to)
{
    char path[] = "/tmp/viXXXXXX";
    int fd = mkstemp(path), err;

    if (fd < 0) {
        complain("/tmp: %s", strerror(errno));
        return -1;
    }
    unlink(path);
    err = write_text(fd, from, to);
    if (err) {
        complain("/tmp: %s", strerror(err));
        close(fd);
        return -1;
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

// Puts what a command writes into the text at pos; the number of bytes, or -1.
static long read_command(const char *command, int in, size_t pos, int *status)
{
    int ends[2], err;
    pid_t pid;
    long got;

    if (pipe(ends) < 0) {
        complain("%s", strerror(errno));
        return -1;
    }
    fcntl(ends[0], F_SETFD, FD_CLOEXEC);
    fcntl(ends[1], F_SETFD, FD_CLOEXEC);
    leave_signals(true);
    screen_suspend();
    if (shell(command, in, ends[1], &pid) < 0) {
        close(ends[0]);
        close(ends[1]);
        screen_resume();
        leave_signals(false);
        return -1;
    }
    close(ends[1]);
    got = text_read(pos, ends[0]);
    err = errno;
    close(ends[0]);
    while (waitpid(pid, status, 0) < 0 && errno == EINTR)
        ;
    screen_resume();
    leave_signals(false);
    if (got < 0)
        complain("%s", err == ENOMEM ? "The output is too big" : strerror(err));
    else if (got && text_at(pos + (size_t)got - 1) != '\n' && text_insert(pos + (size_t)got, "\n", 1))
        got++;
    return got;
}

// ---- lines of commands

static bool ex_run(const char *line);

// Puts file names where % and # stand for them, and the last command where ! does.
static bool expand(const char *s, char *to, size_t size, bool command)
{
    size_t n = 0;

    for (; *s; s++) {
        const char *in = NULL;

        if (*s == '\\' && s[1] && strchr("%#!", s[1])) {
            s++;
        } else if (*s == '%') {
            in = file_name;
        } else if (*s == '#') {
            in = other_name;
        } else if (*s == '!' && command) {
            in = last_shell;
        }
        if (*s == '%' || *s == '#') {
            if (!in && s[-1] != '\\') {
                complain("There is no file name for %c", *s);
                return false;
            }
        }
        if (in ? n + strlen(in) >= size : n + 1 >= size) {
            complain("The line is too long");
            return false;
        }
        if (in) {
            strcpy(to + n, in);
            n += strlen(in);
        } else {
            to[n++] = *s;
        }
    }
    to[n] = '\0';
    return true;
}

static bool expand_command(const char *s, char *to, size_t size)
{
    while (isspace((unsigned char)*s))
        s++;
    if (!expand(s, to, size, true))
        return false;
    if (!*to) {
        complain("There is no command");
        return false;
    }
    strcpy(last_shell, to);
    return true;
}

void ex_filter(size_t from, size_t to, const char *typed)
{
    char command[LINE_MAX_TYPED];
    int in, status = 0;
    long got;
    size_t lines = line_number(to - 1) - line_number(from) + 1;

    if (!expand_command(typed, command, sizeof command) || (in = part_file(from, to)) < 0)
        return;
    forget_line();
    // the output goes in after the lines first, so that they are still there if it does not fit
    got = read_command(command, in, to, &status);
    close(in);
    if (got < 0)
        return;
    text_delete(from, to);
    set_cursor(from);
    set_cursor(indent_end(line_start(cursor)));
    cursor_onto_text();
    if (status)
        say("The command's exit status was %d", status_of(status));
    else
        say("%u line%s filtered", (unsigned)lines, lines == 1 ? "" : "s");
}

static void skip_blanks(const char **s)
{
    while (**s == ' ' || **s == '\t')
        ++*s;
}

// Copies a pattern up to the mark that ends it, and goes past that.
static bool take_pattern(const char **s, char mark, char *to)
{
    size_t n = 0;
    bool set = false;

    for (; **s && (**s != mark || set); ++*s) {
        if (**s == '\\' && (*s)[1]) {
            // the mark itself, which means nothing else
            if ((*s)[1] == mark && mark != '|')
                ++*s;
            else if (n < LINE_MAX_TYPED - 2)
                to[n++] = *(*s)++;
        } else if (**s == '[' && !set) {
            const char *end = *s + 1;

            if (*end == '^')
                end++;
            if (*end == ']')
                end++;
            set = strchr(end, ']') != NULL;
        } else if (**s == ']' && set && (*s)[-1] != '[' && !((*s)[-1] == '^' && (*s)[-2] == '[')) {
            set = false;
        }
        if (n >= LINE_MAX_TYPED - 1) {
            complain("The pattern is too long");
            return false;
        }
        to[n++] = **s;
    }
    to[n] = '\0';
    if (**s)
        ++*s;
    return true;
}

// One address; 1 if there was one, 0 if not, -1 if it is wrong.
static int address(const char **s, long *line)
{
    int found = 1;

    skip_blanks(s);
    if (isdigit((unsigned char)**s)) {
        *line = strtol(*s, (char **)s, 10);
    } else if (**s == '.') {
        ++*s;
        *line = (long)line_number(cursor);
    } else if (**s == '$') {
        ++*s;
        *line = (long)text_lines;
    } else if (**s == '\'') {
        int c = (*s)[1], m = c == '\'' || c == '`' ? MARK_CONTEXT : c >= 'a' && c <= 'z' ? c - 'a' : -1;

        if (m < 0 || marks[m] == NOWHERE) {
            complain("There is no such mark");
            return -1;
        }
        *s += 2;
        *line = (long)line_number(marks[m] < text_len ? marks[m] : text_len - 1);
    } else if (**s == '/' || **s == '?') {
        char mark = *(*s)++, pattern[LINE_MAX_TYPED];
        size_t at = mark == '/' ? line_end(cursor) : line_start(cursor);

        if (!take_pattern(s, mark, pattern) || !use_pattern(pattern) || !find_pattern(mark == '/', at, &at))
            return -1;
        *line = (long)line_number(at);
    } else {
        *line = (long)line_number(cursor);
        found = 0;
    }
    for (;;) {
        long by = 1;
        int sign;

        skip_blanks(s);
        if (**s != '+' && **s != '-')
            break;
        sign = *(*s)++ == '+' ? 1 : -1;
        if (isdigit((unsigned char)**s))
            by = strtol(*s, (char **)s, 10);
        *line += sign * by;
        found = 1;
    }
    return found;
}

struct command {
    long from, to;   // the lines given, or those that are meant if none are
    int given;       // how many addresses there were
    bool force;
    const char *rest;
};

static size_t range_start(const struct command *c)
{
    return line_at((size_t)(c->from ? c->from : 1));
}

static size_t range_end(const struct command *c)
{
    return line_next(line_at((size_t)(c->to ? c->to : 1)));
}

static void to_line_start(size_t pos)
{
    set_cursor(indent_end(line_start(pos < text_len ? pos : text_len - 1)));
    cursor_onto_text();
}

static bool is_part(const char *word, size_t n, const char *name, size_t least)
{
    return n >= least && n <= strlen(name) && strncmp(word, name, n) == 0;
}

// whether the command being run is one that :g gives
static bool running;

// ---- :s

static int change_letter(int c, int before, int how)
{
    bool up = how == 'u' || how == 'U';

    // the second byte of a letter with an accent has its case
    if (before == 0xc3 && how)
        return up ? (c >= 0xa0 && c < 0xbf && c != 0xb7 ? c - 0x20 : c) : c < 0x9f && c != 0x97 ? c + 0x20 : c;
    return c >= 0x80 || !how ? c : up ? toupper(c) : tolower(c);
}

static bool add_changed(const char *s, size_t n, int *once, int how)
{
    static int before;

    for (size_t i = 0; i < n; i++) {
        int c = (unsigned char)s[i];
        char made = (char)change_letter(c, before, *once ? *once : how);

        before = c;
        if (c != 0xc3)
            *once = 0;
        if (!keep_add(KEEP_WORK, &made, 1))
            return false;
    }
    return true;
}

// Puts together what takes the place of a match.
static bool make_replacement(const struct match *m)
{
    int once = 0, how = 0;

    keep_cut(KEEP_WORK, 0);
    for (const char *s = sub_with; *s; s++) {
        int group = -1;
        char c = *s;

        if (c == '&') {
            group = 0;
        } else if (c == '\\' && s[1]) {
            c = *++s;
            if (c >= '0' && c <= '9')
                group = c - '0';
            else if (c == 'u' || c == 'l') {
                once = c;
                continue;
            } else if (c == 'U' || c == 'L') {
                how = c;
                continue;
            } else if (c == 'E' || c == 'e') {
                how = once = 0;
                continue;
            } else if (c == 'r' || c == 'n' || c == '\r') {
                c = '\n';
            } else if (c == 't') {
                c = '\t';
            }
        } else if (c == '\r') {
            c = '\n';
        }
        if (group < 0) {
            if (!add_changed(&c, 1, &once, how))
                return false;
            continue;
        }
        if (m->from[group] == NOWHERE || m->to[group] == NOWHERE)
            continue;
        for (size_t at = m->from[group]; at < m->to[group]; at++) {
            char one = (char)text_at(at);

            if (!add_changed(&one, 1, &once, how))
                return false;
        }
    }
    return true;
}

static bool substitute(size_t first, size_t count, const char *flags)
{
    bool all = strchr(flags, 'g') != NULL, ask = strchr(flags, 'c') != NULL, only_count = strchr(flags, 'n') != NULL;
    bool one_case = strchr(flags, 'i') != NULL, stop = false;
    size_t line = line_at(first), done = 0, lines = 0, last = NOWHERE;
    bool was = opt.ignorecase, ok;

    if (one_case)
        opt.ignorecase = true;
    ok = use_pattern(sub_pattern);
    opt.ignorecase = was;
    if (!ok)
        return false;
    for (; count && line < text_len && !stop; count--) {
        size_t end = line_end(line), at = line, after = NOWHERE;
        bool here = false;
        struct match m;

        while (!stop && regex_find(line, end, at, &m)) {
            size_t from = m.from[0], to = m.to[0], len;
            bool yes = true;

            // where a match ends is not one more place for a pattern that may match nothing
            if (from == to && from == after) {
                at = next_char(from);
                if (at >= end)
                    break;
                after = NOWHERE;
                continue;
            }
            if (ask) {
                cursor = from;
                say("Replace this? (y/n/all/last/quit)");
                screen_refresh();
                int c = read_key();

                yes = c == 'y' || c == 'a' || c == 'l';
                stop = c == 'q' || c == 'l' || c == ESC || c == KEY_CTRL('C');
                if (c == 'a')
                    ask = false;
                say("%s", "");
            }
            len = to - from;
            if (yes && !only_count) {
                if (!make_replacement(&m))
                    goto no_memory;
                len = keep_len(KEEP_WORK);
                if (!text_delete(from, to))
                    return false;
                if (!text_insert_kept(from, KEEP_WORK, 0, len))
                    goto no_memory;
                end = end - (to - from) + len;
            }
            if (yes) {
                done++;
                here = true;
                last = line_start(from + len < text_len ? from + len : from);
            }
            after = at = from + len;
            if (to == from) {
                after = NOWHERE;
                at = next_char(at);
            }
            if (at >= end || (!all && yes))
                break;
        }
        if (regex_gave_up) {
            complain("The pattern takes too long to match");
            return false;
        }
        lines += here;
        line = end + 1;
    }
    keep_cut(KEEP_WORK, 0);
    if (only_count) {
        say("%u match%s on %u line%s", (unsigned)done, done == 1 ? "" : "es", (unsigned)lines, lines == 1 ? "" : "s");
        return true;
    }
    if (!done) {
        // for :g it is only one line of those that it looks at
        if (running)
            return true;
        if (!ask && !stop)
            complain("Not found: %s", last_pattern);
        return stop || ask;
    }
    forget_line();
    to_line_start(last);
    if (lines > 2)
        say("%u substitution%s on %u lines", (unsigned)done, done == 1 ? "" : "s", (unsigned)lines);
    return true;

no_memory:
    complain("Not enough memory; %u done", (unsigned)done);
    return false;
}

static bool substitute_typed(struct command *c)
{
    const char *s = c->rest;
    char flags[8] = "";
    size_t n = 0, count;

    if (*s && !isalnum((unsigned char)*s) && !strchr(" \"|\\", *s)) {
        char mark = *s++, pattern[LINE_MAX_TYPED], with[LINE_MAX_TYPED];

        if (!take_pattern(&s, mark, pattern))
            return false;
        for (; *s && *s != mark; s++) {
            const char *in = NULL;

            if (*s == '\\' && s[1] == '~') {
                s++;
            } else if (*s == '\\' && s[1]) {
                if (s[1] == mark)
                    s++;
                else if (n + 2 < sizeof with)
                    with[n++] = *s++;
            } else if (*s == '~') {
                in = sub_with;
            }
            if (in ? n + strlen(in) + 1 >= sizeof with : n + 1 >= sizeof with) {
                complain("The line is too long");
                return false;
            }
            if (in) {
                strcpy(with + n, in);
                n += strlen(in);
            } else {
                with[n++] = *s;
            }
        }
        with[n] = '\0';
        if (*s)
            s++;
        strcpy(sub_pattern, *pattern ? pattern : last_pattern);
        strcpy(sub_with, with);
    }
    if (!*sub_pattern) {
        complain("There is no substitution to do again");
        return false;
    }
    for (n = 0; *s && strchr("gcin&", *s); s++)
        if (*s != '&' && n < sizeof flags - 1)
            flags[n++] = *s;
    flags[n] = '\0';
    skip_blanks(&s);
    count = isdigit((unsigned char)*s) ? strtoul(s, (char **)&s, 10) : 0;
    if (*s) {
        complain("What is %s after the substitution?", s);
        return false;
    }
    if (count) {
        c->from = c->to;
        c->to += (long)count - 1;
    }
    return substitute((size_t)c->from, (size_t)(c->to - c->from + 1), flags);
}

bool ex_repeat_substitute(void)
{
    if (!*sub_pattern) {
        complain("There is no substitution to do again");
        return false;
    }
    return substitute(line_number(cursor), 1, "");
}

// ---- :g

static bool global(struct command *c, bool with)
{
    const char *s = c->rest;
    char mark, pattern[LINE_MAX_TYPED];
    size_t done = 0;

    if (running) {
        complain(":g cannot have another in it");
        return false;
    }
    if (c->force)
        with = !with;
    if (!c->given) {
        c->from = 1;
        c->to = (long)text_lines;
    }
    mark = *s;
    if (!mark || isalnum((unsigned char)mark) || mark == ' ') {
        complain("Use :g/PATTERN/COMMAND");
        return false;
    }
    s++;
    if (!take_pattern(&s, mark, pattern) || !use_pattern(pattern))
        return false;
    strcpy(pattern, last_pattern);
    running = true;
    remember_place();
    marks[MARK_NEXT] = range_start(c);
    marks[MARK_LAST] = range_end(c);
    while (marks[MARK_NEXT] < marks[MARK_LAST] && marks[MARK_NEXT] < text_len && !failed) {
        size_t line = marks[MARK_NEXT];
        struct match m;

        // one that has been joined to the line before is no longer a line
        if (line && text_at(line - 1) != '\n') {
            marks[MARK_NEXT] = line_next(line);
            continue;
        }

        marks[MARK_NEXT] = line_next(line);
        // the command may have searched for something else
        if (!use_pattern(pattern))
            break;
        if (regex_find(line, line_end(line), line, &m) != with)
            continue;
        done++;
        cursor = line;
        if (*s)
            ex_run(s);
    }
    running = false;
    if (failed)
        return false;
    if (!done)
        complain("No line %s: %s", with ? "has" : "is without", pattern);
    else if (!*s)
        say("%u line%s", (unsigned)done, done == 1 ? "" : "s");
    to_line_start(cursor);
    return done > 0;
}

// ---- :set

static const struct {
    const char *name, *brief;
    bool *yes;
    int *number;
} settings[] = {
    { "autoindent", "ai", &opt.autoindent, NULL }, { "expandtab", "et", &opt.expandtab, NULL },
    { "ignorecase", "ic", &opt.ignorecase, NULL }, { "list", "list", &opt.list, NULL },
    { "number", "nu", &opt.number, NULL },         { "readonly", "ro", &opt.readonly, NULL },
    { "shiftwidth", "sw", NULL, &opt.shiftwidth }, { "showmatch", "sm", &opt.showmatch, NULL },
    { "smartcase", "scs", &opt.smartcase, NULL },  { "tabstop", "ts", NULL, &opt.tabstop },
    { "wrapscan", "ws", &opt.wrapscan, NULL },
};
#define SETTINGS (sizeof settings / sizeof *settings)

static bool set_options(const char *s)
{
    skip_blanks(&s);
    if (!*s || strcmp(s, "all") == 0) {
        char text[160];
        size_t n = 0;

        for (size_t i = 0; i < SETTINGS; i++)
            n += (size_t)(settings[i].yes ? snprintf(text + n, sizeof text - n, "%s%s ", *settings[i].yes ? "" : "no", settings[i].brief)
                                          : snprintf(text + n, sizeof text - n, "%s=%d ", settings[i].brief, *settings[i].number));
        if (n <= (size_t)cols) {
            say("%s", text);
            return true;
        }
        // all of it is to be seen on a narrow screen too
        screen_suspend();
        write(1, "\n", 1);
        write(1, text, n);
        press_enter();
        screen_resume();
        return true;
    }
    while (*s) {
        char word[40];
        size_t n = 0, i;
        char *value;

        while (*s && *s != ' ' && *s != '\t' && n < sizeof word - 1)
            word[n++] = *s++;
        word[n] = '\0';
        skip_blanks(&s);
        value = strchr(word, '=');
        if (value)
            *value++ = '\0';

        const char *name = word;
        bool off = strncmp(name, "no", 2) == 0 && strcmp(name, "nowhere") != 0;

        for (int again = 0; again < 2; again++) {
            for (i = 0; i < SETTINGS; i++)
                if (strcmp(name, settings[i].name) == 0 || strcmp(name, settings[i].brief) == 0)
                    break;
            // number begins with nu, but nothing of it is left after no
            if (i < SETTINGS || !off || again)
                break;
            name += 2;
        }
        off = name != word;
        if (i == SETTINGS) {
            complain("There is no option %s", word);
            return false;
        }
        if (settings[i].yes) {
            if (value) {
                complain("%s takes no value", settings[i].name);
                return false;
            }
            *settings[i].yes = !off;
        } else if (!value) {
            say("%s=%d", settings[i].name, *settings[i].number);
        } else {
            int to = atoi(value);

            if (to < 1 || to > 32) {
                complain("%s can be 1 to 32", settings[i].name);
                return false;
            }
            *settings[i].number = to;
        }
    }
    return true;
}

// ---- the rest

static bool move_or_copy(struct command *c, bool move)
{
    size_t from = range_start(c), to = range_end(c), len = to - from, pos;
    long after;

    if (address(&c->rest, &after) < 0)
        return false;
    if (after < 0 || after > (long)text_lines) {
        complain("There is no such line");
        return false;
    }
    if (move && after >= c->from && after < c->to) {
        complain("The lines cannot go among themselves");
        return false;
    }
    pos = after ? line_next(line_at((size_t)after)) : 0;
    forget_line();
    keep_cut(KEEP_WORK, 0);
    if (!keep_add_text(KEEP_WORK, from, to) || !text_insert_kept(pos, KEEP_WORK, 0, len)) {
        complain("Not enough memory");
        return false;
    }
    keep_cut(KEEP_WORK, 0);
    if (move) {
        bool up = pos <= from;

        if (!text_delete(up ? from + len : from, up ? to + len : to))
            return false;
        if (!up)
            pos -= len;
    }
    to_line_start(pos + len - 1);
    return true;
}

// The register and count that may follow :d and :y.
static bool take_lines(struct command *c, int *name)
{
    skip_blanks(&c->rest);
    if (isalpha((unsigned char)*c->rest) || *c->rest == '"')
        *name = *c->rest++;
    skip_blanks(&c->rest);
    if (isdigit((unsigned char)*c->rest)) {
        c->from = c->to;
        c->to += strtol(c->rest, (char **)&c->rest, 10) - 1;
        if (c->to > (long)text_lines)
            c->to = (long)text_lines;
    }
    if (*c->rest) {
        complain("What is %s?", c->rest);
        return false;
    }
    return true;
}

static bool read_into(struct command *c, const char *name)
{
    char full[LINE_MAX_TYPED];
    size_t pos = c->given && !c->to ? 0 : range_end(c);
    int fd, status = 0;
    long got;

    forget_line();
    if (*name == '!' || c->force) {
        if (!expand_command(*name == '!' ? name + 1 : name, full, sizeof full))
            return false;
        got = read_command(full, -1, pos, &status);
        if (got < 0)
            return false;
    } else {
        if (!expand(name, full, sizeof full, false))
            return false;
        name = *full ? full : file_name;
        if (!name) {
            complain("There is no file name");
            return false;
        }
        fd = open(name, O_RDONLY);
        if (fd < 0) {
            complain("%s: %s", name, strerror(errno));
            return false;
        }
        got = text_read(pos, fd);

        int err = errno;

        close(fd);
        if (got < 0) {
            complain("%s: %s", name, err == ENOMEM ? "not enough memory" : strerror(err));
            return false;
        }
        if (got && text_at(pos + (size_t)got - 1) != '\n')
            text_insert(pos + (size_t)got, "\n", 1);
        say("\"%s\" %ld bytes read", name, got);
    }
    if (got)
        to_line_start(pos);
    return true;
}

static bool source(const char *name)
{
    char line[LINE_MAX_TYPED];
    static int depth;
    FILE *f = fopen(name, "r");
    bool ok = true;

    if (!f || depth > 3) {
        complain("%s: %s", name, f ? "goes too deep" : strerror(errno));
        if (f)
            fclose(f);
        return false;
    }
    depth++;
    while (ok && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = '\0';
        ok = ex_run(line);
    }
    depth--;
    fclose(f);
    return ok;
}

static bool write_typed(struct command *c, bool then_quit)
{
    char full[LINE_MAX_TYPED];
    size_t from = c->given ? range_start(c) : 0, to = c->given ? range_end(c) : text_len;
    const char *s = c->rest;
    bool add = false;

    if (*s == '!' && !then_quit) {
        int in;

        if (!expand_command(s + 1, full, sizeof full) || (in = part_file(from, text_none ? from : to)) < 0)
            return false;
        run_shown(full, in);
        close(in);
        return true;
    }
    if (strncmp(s, ">>", 2) == 0) {
        add = true;
        s += 2;
        skip_blanks(&s);
    }
    if (!expand(s, full, sizeof full, false) || !write_file(*full ? full : NULL, from, to, add, c->force))
        return false;
    return !then_quit || leave(c->force);
}

// Cuts a line where another command follows; the start of that, or NULL.
static char *cut_command(char *s)
{
    for (; *s; s++) {
        if ((*s == '\\' || *s == KEY_CTRL('V')) && s[1]) {
            s++;
        } else if (*s == '|') {
            *s = '\0';
            return s + 1;
        }
    }
    return NULL;
}

static bool do_ex(struct command *c, const char *word, size_t n)
{
    char full[LINE_MAX_TYPED];
    int name = 0;

    if (is_part(word, n, "write", 1))
        return write_typed(c, false);
    if (is_part(word, n, "wq", 2))
        return write_typed(c, true);
    if (is_part(word, n, "wnext", 2))
        return write_typed(c, false) && go_to_file(file_now + 1, false);
    if (is_part(word, n, "xit", 1) || is_part(word, n, "exit", 3)) {
        if (text_changed || *c->rest)
            return write_typed(c, true);
        return leave(c->force);
    }
    if (is_part(word, n, "quit", 1) || is_part(word, n, "qall", 2))
        return leave(c->force);
    if (is_part(word, n, "edit", 1)) {
        if (!expand(c->rest, full, sizeof full, false))
            return false;
        if (!*full && !file_name) {
            complain("There is no file name");
            return false;
        }
        return edit_file(*full ? full : file_name, c->force);
    }
    if (is_part(word, n, "read", 1))
        return read_into(c, c->rest);
    if (is_part(word, n, "next", 1))
        return go_to_file(file_now + 1, c->force);
    if (is_part(word, n, "previous", 2) || is_part(word, n, "Next", 1))
        return go_to_file(file_now - 1, c->force);
    if (is_part(word, n, "rewind", 3))
        return go_to_file(0, c->force);
    if (is_part(word, n, "args", 2)) {
        size_t used = 0;

        full[0] = '\0';
        for (int i = 0; i < nfiles && used < sizeof full - 1; i++)
            used += (size_t)snprintf(full + used, sizeof full - used, i == file_now ? "[%s] " : "%s ", files[i]);
        say("%s", full);
        return true;
    }
    if (is_part(word, n, "file", 1)) {
        if (!expand(c->rest, full, sizeof full, false))
            return false;
        if (*full) {
            set_name(&file_name, full);
            file_known = false;
        }
        ex_status();
        return true;
    }
    if (is_part(word, n, "set", 2))
        return set_options(c->rest);
    if (is_part(word, n, "delete", 1) || is_part(word, n, "yank", 1)) {
        size_t from, to;

        if (!take_lines(c, &name))
            return false;
        from = range_start(c);
        to = range_end(c);
        if (name && register_named(name) < 0) {
            complain("Registers are a to z");
            return false;
        }
        if (!register_set(name, from, to, true) && *word == 'y') {
            complain("Not enough memory to copy that much");
            return false;
        }
        if (*word == 'd') {
            forget_line();
            if (!text_delete(from, to))
                return false;
            to_line_start(from);
        }
        return true;
    }
    if (is_part(word, n, "put", 2)) {
        skip_blanks(&c->rest);
        size_t was = cursor;

        cursor = range_start(&(struct command){ .from = c->to });
        if (register_put(*c->rest, c->force || !c->to, true, 1))
            return true;
        cursor = was;
        return false;
    }
    if (is_part(word, n, "join", 1)) {
        long count = c->given > 1 ? c->to - c->from : 1;

        cursor = range_start(c);
        if (c->given < 2 && c->from == (long)text_lines)
            return false;
        forget_line();
        if (count > 0 && !join_lines(cursor, (size_t)count, !c->force))
            return false;
        to_line_start(cursor);
        return true;
    }
    if (is_part(word, n, "move", 1))
        return move_or_copy(c, true);
    if (is_part(word, n, "copy", 2) || is_part(word, n, "t", 1))
        return move_or_copy(c, false);
    if (is_part(word, n, "mark", 2) || is_part(word, n, "k", 1)) {
        if (*c->rest < 'a' || *c->rest > 'z') {
            complain("Marks are a to z");
            return false;
        }
        marks[*c->rest - 'a'] = indent_end(range_start(&(struct command){ .from = c->to }));
        return true;
    }
    if (is_part(word, n, "undo", 1) || is_part(word, n, "redo", 3)) {
        if (!undo_step(*word == 'r', &cursor)) {
            complain("Nothing more to %s", *word == 'r' ? "redo" : "undo");
            return false;
        }
        forget_line();
        cursor_onto_text();
        return true;
    }
    if (is_part(word, n, "shell", 2)) {
        run_shown(NULL, -1);
        return true;
    }
    if (is_part(word, n, "source", 2))
        return expand(c->rest, full, sizeof full, false) && source(full);
    if (is_part(word, n, "version", 2)) {
        say("vi for Pimix");
        return true;
    }
    if (is_part(word, n, "help", 1)) {
        say("See man vi; :q! quits without writing");
        return true;
    }
    complain("There is no command :%.*s", (int)n, word);
    return false;
}

static bool ex_run(const char *line)
{
    char text[LINE_MAX_TYPED], *next = NULL;
    const char *s = text, *word;
    struct command c = { .given = 0 };
    size_t n = 0, home = cursor;
    long at;
    bool ok;

    while (*line == ':' || *line == ' ' || *line == '\t')
        line++;
    if (!*line || *line == '"')
        return true;
    if (strlen(line) >= sizeof text) {
        complain("The line is too long");
        return false;
    }
    strcpy(text, line);

    // ---- the lines it is for
    if (*s == '%') {
        s++;
        c.from = 1;
        c.to = (long)text_lines;
        c.given = 2;
    } else {
        c.from = c.to = (long)line_number(cursor);
        for (;;) {
            int got = address(&s, &at);

            if (got < 0)
                return false;
            if (got || *s == ',' || *s == ';') {
                c.from = c.given ? c.to : at;
                c.to = at;
                c.given = c.given ? 2 : 1;
            }
            if (*s != ',' && *s != ';')
                break;
            if (*s++ == ';' && at >= 1 && at <= (long)text_lines)
                cursor = line_at((size_t)at);
            // an address left out after a comma is the cursor's line
            const char *look = s;

            skip_blanks(&look);
            if (!*look || (isalpha((unsigned char)*look) || strchr("!<>&=", *look))) {
                c.from = c.to;
                c.to = (long)line_number(cursor);
                c.given = 2;
                break;
            }
        }
        cursor = home;
    }
    if (c.from > c.to) {
        at = c.from;
        c.from = c.to;
        c.to = at;
    }
    skip_blanks(&s);
    if (c.from < 0 || c.to > (long)text_lines) {
        if (*s) {
            complain("There is no such line");
            return false;
        }
        c.to = c.to > (long)text_lines ? (long)text_lines : 1;
    }

    // ---- the command
    word = s;
    if (!*s || *s == '|') {
        next = cut_command(text + (s - text));
        if (c.given) {
            remember_place();
            to_line_start(line_at((size_t)(c.to ? c.to : 1)));
        }
        return !next || ex_run(next);
    }
    if (*s == 'k' && s[1] != 'e') {
        n = 1;
    } else if (*s == 's' && (!s[1] || !isalpha((unsigned char)s[1]) || (strchr("gcin", s[1]) && (!s[2] || strchr("gcin ", s[2]))))) {
        n = 1;
    } else {
        while (isalpha((unsigned char)s[n]))
            n++;
    }
    c.rest = s + n;
    if (n && *c.rest == '!' && !is_part(word, n, "substitute", 1)) {
        c.force = true;
        c.rest++;
    }
    if (!is_part(word, n, "substitute", 1) || n > 1)
        skip_blanks(&c.rest);

    // the rest of the line is all for these
    if (is_part(word, n, "global", 1))
        return global(&c, true);
    if (is_part(word, n, "vglobal", 1))
        return global(&c, false);
    if (*s == '!') {
        char command[LINE_MAX_TYPED];

        if (c.given) {
            ex_filter(range_start(&c), range_end(&c), s + 1);
            return !failed;
        }
        if (!expand_command(s + 1, command, sizeof command))
            return false;
        run_shown(command, -1);
        return true;
    }
    if (!((is_part(word, n, "read", 1) || is_part(word, n, "write", 1)) && (*c.rest == '!' || (c.force && *word == 'r'))))
        next = cut_command(text + (c.rest - text));
    if (n) {
        // blanks at the end are not part of a file's name
        char *end = text + (c.rest - text) + strlen(c.rest);

        while (end > c.rest && isspace((unsigned char)end[-1]) && *word != 's' && (end - 1 == c.rest || end[-2] != '\\'))
            *--end = '\0';
    }
    if (is_part(word, n, "substitute", 1)) {
        ok = c.from > 0 ? substitute_typed(&c) : (complain("There is no such line"), false);
    } else if (*s == '&') {
        c.rest = s + 1;
        ok = substitute_typed(&c);
    } else if (*s == '=') {
        say("%ld", c.given ? c.to : (long)text_lines);
        ok = true;
    } else if (*s == '<' || *s == '>') {
        int by = 0;

        while (*s == *word) {
            s++;
            by++;
        }
        ok = shift_lines(range_start(&c), range_end(&c), *word == '>' ? by : -by);
        to_line_start(line_at((size_t)c.to));
    } else if (!n) {
        complain("There is no command :%c", *s);
        ok = false;
    } else {
        ok = do_ex(&c, word, n);
    }
    return ok && next && !finished ? ex_run(next) : ok;
}

void ex_line(const char *line)
{
    ex_run(line);
    if (cursor >= text_len)
        cursor = text_len - 1;
    cursor_onto_text();
    want_col = cursor_column(cursor);
}

void ex_prompt(const char *start)
{
    char line[LINE_MAX_TYPED];

    strcpy(line, start);
    if (read_line(":", line, sizeof line, KEEP_COMMANDS))
        ex_line(line);
}

void ex_settings(void)
{
    const char *init = getenv("EXINIT"), *home = getenv("HOME");
    char path[PATH_MAX];

    if (init) {
        ex_line(init);
    } else if (home && snprintf(path, sizeof path, "%s/.exrc", home) < (int)sizeof path && access(path, R_OK) == 0) {
        source(path);
    }
}

void ex_start(int argc, char **argv, bool readonly)
{
    files = argv;
    nfiles = argc;
    always_readonly = readonly;
}

void ex_open_first(void)
{
    if (nfiles)
        open_file(files[0]);
    else
        set_cursor(0);
}
