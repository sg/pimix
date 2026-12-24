// Pimix has no system log; Dropbear's messages go to standard error.
#ifndef PIMIX_SSH_SYSLOG_H
#define PIMIX_SSH_SYSLOG_H

#define LOG_ERR 3
#define LOG_WARNING 4
#define LOG_NOTICE 5
#define LOG_INFO 6
#define LOG_DEBUG 7

#define LOG_PID 1
#define LOG_AUTH (4 << 3)
#define LOG_AUTHPRIV (10 << 3)

#define openlog(name, options, facility) ((void)0)
#define syslog(priority, ...) ((void)(priority))
#define closelog() ((void)0)

#endif
