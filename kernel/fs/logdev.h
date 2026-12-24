#ifndef PIMIX_FS_LOGDEV_H
#define PIMIX_FS_LOGDEV_H

// The longest message that /dev/log keeps, with what it puts in front; the rest is cut off.
#define LOG_LINE_MAX 256

// Adds /dev/log, a queue of the messages that programs have for syslogd. Any program may write
// to it, each write being one message, and root reads them, one with each read, as the number
// of the user the writer acts as, a space and what was written. Those that there is no room for
// are counted, and the count is given as a message once the queue has been read.
int logdev_init(void);

#endif
