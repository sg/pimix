// What Dropbear calls that Pimix does not have.

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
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
