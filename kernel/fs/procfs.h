#ifndef PIMIX_FS_PROCFS_H
#define PIMIX_FS_PROCFS_H

// The files under /proc, in which the kernel says what it is doing: each is text that is put
// together when the file is read.

struct proc_text;

// Adds to the text of the file being read.
void proc_printf(struct proc_text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
// Adds a file called name to /proc; show is called for each read of it.
int proc_add(const char *name, void (*show)(struct proc_text *t));
// Mounts /proc, with the files the file layer itself has to show.
int proc_init(void);

#endif
