#ifndef PIMIX_CORE_SYSINFO_H
#define PIMIX_CORE_SYSINFO_H

// Adds the files of /proc in which the kernel says how it is: processes, meminfo, kmsg,
// uptime and version.
void sysinfo_init(void);

#endif
