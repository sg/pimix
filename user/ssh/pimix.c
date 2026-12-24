// What Dropbear calls that Pimix does not have.

#include <crypt.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <syslog.h>
#include <termios.h>
#include <unistd.h>

// Dropbear takes a Ctrl-C in a password for wanting to stop. In the C library's getpass(), which
// this takes the place of, it is not seen until Enter is pressed; here it ends the line itself.
char *getpass(const char *prompt)
{
    static char line[256];
    struct termios was, quiet;
    FILE *tty = fopen("/dev/tty", "r+");
    char *got;

    if (!tty)
        return NULL;
    if (tcgetattr(fileno(tty), &was) < 0) {
        fclose(tty);
        return NULL;
    }
    quiet = was;
    quiet.c_lflag &= ~(tcflag_t)(ECHO | ISIG);
    quiet.c_lflag |= ICANON;
    quiet.c_cc[VEOL] = 3;
    tcsetattr(fileno(tty), TCSAFLUSH, &quiet);
    fputs(prompt, tty);
    fflush(tty);
    // not fgets(), which would go on to a newline
    ssize_t n = read(fileno(tty), line, sizeof line - 1);

    got = n > 0 ? line : NULL;
    if (got) {
        line[n] = 0;
        line[strcspn(line, "\n")] = 0;
    }
    tcsetattr(fileno(tty), TCSAFLUSH, &was);
    fputc('\n', tty);
    fclose(tty);
    return got;
}

// Dropbear's messages are sshd's in the log. They go to standard error as well, which sshd has
// lead nowhere unless it was asked to say who connects.
void pimix_openlog(const char *ident, int options, int facility)
{
    (void)ident;
    openlog("sshd", options | LOG_PERROR, facility);
}

// What /etc/shadow has for the user, or NULL for one it does not have.
char *pimix_password(const char *user)
{
    static char line[256];
    size_t len = strlen(user);
    FILE *f = fopen("/etc/shadow", "r");
    char *found = NULL;

    while (f && !found && fgets(line, sizeof line, f)) {
        if (!strncmp(line, user, len) && line[len] == ':') {
            found = line + len + 1;
            found[strcspn(found, ":\n")] = 0;
        }
    }
    if (f)
        fclose(f);
    return found;
}

#define TEXT_OF(number) #number
#define ROUNDS(number)  TEXT_OF(number)
// what a password could be kept as, with rounds and a salt but no hash, so that nothing matches it
#define CRYPT_NO_ONE "$pbkdf2-sha256$" ROUNDS(CRYPT_ROUNDS) "$nobodynobody$"

// As crypt(), but takes as long when there is no such user or password, so that the time does not
// tell whoever is guessing which users there are.
char *pimix_crypt(const char *typed, const char *kept)
{
    char *made = kept ? crypt(typed, kept) : NULL;

    if (!made)
        crypt(typed, CRYPT_NO_ONE);
    return made;
}

// Whether the program was given too little for the two key exchanges that need most: mlkem768 has
// a stack of 46 KB, and group 14 takes 52 KB of heap.
int pimix_little_memory(void)
{
    char here;

    return &here - (char *)sbrk(0) < 96 * 1024;
}

// Only -f, which goes on in the background, needs this, and says that it cannot be done.
pid_t fork(void)
{
    errno = ENOSYS;
    return -1;
}

// Dropbear has the system save no memory of a program that fails, which Pimix never does.
int getrlimit(int resource, struct rlimit *limit)
{
    (void)resource;
    memset(limit, 0, sizeof *limit);
    return 0;
}

int setrlimit(int resource, const struct rlimit *limit)
{
    (void)resource;
    (void)limit;
    return 0;
}
