// What the programs that let users in have in common: finding the password an account has,
// checking one that was typed against it, and turning the process into the user.

#ifndef PIMIX_ACCOUNT_H
#define PIMIX_ACCOUNT_H

#include <crypt.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <termios.h>
#include <unistd.h>

#define SHADOW "/etc/shadow"
// what a line of /etc/shadow has after the name, at its longest
#define HASH_MAX 160

// Copies what /etc/shadow keeps for the account, which is nothing for one without a
// password. Returns 0, or -1 if the account has no line there or the file cannot be read.
__attribute__((unused)) static int account_hash(const char *name, char *hash, size_t size)
{
    FILE *f = fopen(SHADOW, "r");
    char line[HASH_MAX + 64];
    size_t len = strlen(name);
    int found = -1;

    while (f && found && fgets(line, sizeof line, f)) {
        if (strncmp(line, name, len) || line[len] != ':')
            continue;
        line[len + 1 + strcspn(line + len + 1, ":\n")] = 0;
        snprintf(hash, size, "%s", line + len + 1);
        found = 0;
    }
    if (f)
        fclose(f);
    return found;
}

// Whether what was typed is the password kept. Nothing typed matches an account that has no
// password, or one whose line holds something that is not a password, such as "*".
__attribute__((unused)) static int account_check(const char *hash, const char *typed)
{
    const char *made = hash[0] ? crypt(typed, hash) : NULL;

    return made && !strcmp(made, hash);
}

// Asks on the terminal without showing what is typed. Returns 0, or -1 at the end of input.
__attribute__((unused)) static int account_ask(const char *prompt, char *buf, size_t size)
{
    struct termios was, quiet;
    int is_terminal = tcgetattr(0, &was) == 0, got;

    fputs(prompt, stderr);
    fflush(stderr);
    if (is_terminal) {
        quiet = was;
        quiet.c_lflag &= ~(tcflag_t)ECHO;
        quiet.c_lflag |= ICANON | ISIG;
        tcsetattr(0, TCSAFLUSH, &quiet);
    }
    got = fgets(buf, (int)size, stdin) != NULL;
    if (is_terminal) {
        tcsetattr(0, TCSAFLUSH, &was);
        fputc('\n', stderr);
    }
    if (!got)
        return -1;
    buf[strcspn(buf, "\n")] = 0;
    return 0;
}

// The terminal the program is used from, for the log.
__attribute__((unused)) static const char *account_terminal(void)
{
    const char *name = ttyname(0);

    if (!name)
        return "no terminal";
    return strncmp(name, "/dev/", 5) ? name : name + 5;
}

// Makes the process the user's, groups first, since only root can change groups.
__attribute__((unused)) static int account_become(const struct passwd *pw)
{
    return initgroups(pw->pw_name, pw->pw_gid) || setgid(pw->pw_gid) || setuid(pw->pw_uid) ? -1 : 0;
}

// The environment a session starts with, in memory that stays; `term` may be NULL.
__attribute__((unused)) static char **account_environment(const struct passwd *pw, const char *term)
{
    static char text[5][96];
    static char *environment[7];
    int n = 0;

    snprintf(text[0], sizeof text[0], "HOME=%s", pw->pw_dir);
    snprintf(text[1], sizeof text[1], "USER=%s", pw->pw_name);
    snprintf(text[2], sizeof text[2], "LOGNAME=%s", pw->pw_name);
    snprintf(text[3], sizeof text[3], "SHELL=%s", pw->pw_shell);
    for (; n < 4; n++)
        environment[n] = text[n];
    environment[n++] = "PATH=/bin:/usr/bin";
    if (term) {
        snprintf(text[4], sizeof text[4], "TERM=%s", term);
        environment[n++] = text[4];
    }
    environment[n] = NULL;
    return environment;
}

// Starts the user's shell in place of this program, as one that someone has logged in to
// if asked. Only returns if it could not.
__attribute__((unused)) static void account_shell(const struct passwd *pw, int as_login, char **environment)
{
    const char *shell = pw->pw_shell[0] ? pw->pw_shell : "/bin/sh";
    const char *base = strrchr(shell, '/');
    char name[64];

    // a dash before its name is how a shell is told to read /etc/profile
    snprintf(name, sizeof name, "%s%s", as_login ? "-" : "", base ? base + 1 : shell);
    execve(shell, (char *[]){ name, NULL }, environment);
    perror(shell);
}

// Changes one line of a file in /etc that has a line for each name: the line that begins
// with the name and a colon is replaced, or the new one is added at the end if there was
// none; with line NULL, the name's line is taken out. The new file is written beside the old
// and takes its place in one step, so that a loss of power leaves one or the other whole.
// Returns 0, or -1 with errno set.
__attribute__((unused)) static int account_set_line(const char *path, mode_t mode, const char *name, const char *line)
{
    char beside[64], old[HASH_MAX + 512];
    size_t len = strlen(name);
    int replaced = 0;

    snprintf(beside, sizeof beside, "%s.new", path);

    // made only if it is not there, which keeps two programs from changing the file at once
    int fd = open(beside, O_WRONLY | O_CREAT | O_EXCL, mode);
    FILE *out = fd < 0 ? NULL : fdopen(fd, "w"), *in = fopen(path, "r");

    if (!out)
        return -1;
    while (in && fgets(old, sizeof old, in)) {
        if (!strncmp(old, name, len) && old[len] == ':') {
            if (line)
                fprintf(out, "%s\n", line);
            replaced = 1;
        } else {
            fputs(old, out);
            // a last line that lacks its end must not run into the one added after it
            if (old[0] && old[strlen(old) - 1] != '\n')
                fputc('\n', out);
        }
    }
    if (in)
        fclose(in);
    if (!replaced && line)
        fprintf(out, "%s\n", line);
    if (ferror(out) | fclose(out) || rename(beside, path) < 0) {
        int err = errno;

        unlink(beside);
        errno = err;
        return -1;
    }
    return 0;
}

#endif
