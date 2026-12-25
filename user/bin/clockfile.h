// The PicoCalc has no clock that runs without power, so the time is left in a file for /etc/rc to
// put the clock forward to at the next start.

#ifndef CLOCKFILE_H
#define CLOCKFILE_H

#include <fcntl.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define CLOCK_FILE "/var/lib/clock"

// Written in place, not emptied first, so that a loss of power cannot leave the file with no time in
// it, and without stdio's files, since init also does this in a signal's handler.
static void save_time(void)
{
    char text[24];
    int len = snprintf(text, sizeof text, "%lld\n", (long long)time(NULL));
    int fd = open(CLOCK_FILE, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);

    if (fd < 0)
        return;
    write(fd, text, (size_t)len);
    close(fd);
}

#endif
