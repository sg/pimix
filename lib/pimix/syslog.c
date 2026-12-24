#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

// what /dev/log keeps of one message, less what it puts in front
#define LINE_MAX_ 244

static const char *log_tag;
static int log_options, log_facility = LOG_USER, log_mask = 0xff;

void openlog(const char *tag, int options, int facility)
{
    log_tag = tag;
    log_options = options;
    if (facility & LOG_FACMASK)
        log_facility = facility & LOG_FACMASK;
}

void closelog(void)
{
    log_tag = NULL;
    log_options = 0;
    log_facility = LOG_USER;
}

int setlogmask(int mask)
{
    int was = log_mask;

    if (mask)
        log_mask = mask;
    return was;
}

void vsyslog(int priority, const char *format, va_list ap)
{
    char line[LINE_MAX_ + 1], meant[128];
    int err = errno, fd, text;
    const char *why = strstr(format, "%m");
    size_t len;

    if (!(LOG_MASK(LOG_PRI(priority)) & log_mask))
        return;
    if (!(priority & LOG_FACMASK))
        priority |= log_facility;
    len = (size_t)snprintf(line, 8, "<%d>", priority & (LOG_FACMASK | LOG_PRIMASK));
    text = (int)len;
    if (log_tag)
        len += (size_t)snprintf(line + len, 64, log_options & LOG_PID ? "%.40s[%d]: " : "%.40s: ", log_tag, (int)getpid());
    // the C library's printf does not have this one
    if (why && !strchr(strerror(err), '%')) {
        snprintf(meant, sizeof meant, "%.*s%s%s", (int)(why - format), format, strerror(err), why + 2);
        format = meant;
    }
    vsnprintf(line + len, sizeof line - len, format, ap);
    len = strlen(line);
    if (log_options & LOG_PERROR)
        dprintf(2, "%s%s", line + text, line[len - 1] == '\n' ? "" : "\n");
    // opened for each message, so that a program that closes all its files or gives up root
    // can still log
    fd = open("/dev/log", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        write(fd, line, len);
        close(fd);
    }
    errno = err;
}

void syslog(int priority, const char *format, ...)
{
    va_list ap;

    va_start(ap, format);
    vsyslog(priority, format, ap);
    va_end(ap);
}
