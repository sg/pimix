#ifndef PIMIX_FS_PROCFS_H
#define PIMIX_FS_PROCFS_H

// The files under /proc, in which the kernel says what it is doing: each is text that is put
// together when the file is read.

struct proc_text;

// Adds to the text of the file being read.
void proc_printf(struct proc_text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
// Adds a file to /proc at a path such as "uptime" or "net/tcp", one directory deep at most, and
// makes the directory the first time; show is called for each read of the file.
int proc_add(const char *path, void (*show)(struct proc_text *t));
// Mounts /proc, with the files the file layer itself has to show.
int proc_init(void);

#endif
