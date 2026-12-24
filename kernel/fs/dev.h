#ifndef PIMIX_FS_DEV_H
#define PIMIX_FS_DEV_H

#include "fs/vfs.h"

// Devices are files under /dev, which is a file system of its own in memory; a driver adds
// its device with dev_register() and from then on the device can be opened by name.

// Mounts /dev and adds the devices that need no hardware: null, zero and kmsg.
int dev_init(void);
// For a device that is read as a line of text: the line is made afresh for every read, which
// takes its part of it, and the file ends where the line does.
long dev_read_text(struct file *f, void *buf, size_t n, const char *text);
// Adds a character device called name, readable and writable according to mode; data is
// what the driver finds in file->data when the device is opened. A name may have directories
// in it, as gpio/4 has.
int dev_register(const char *name, const struct file_ops *ops, uint32_t mode, void *data);
// The same for a block device, whose driver gives its files a size and so a position.
int dev_register_block(const char *name, const struct file_ops *ops, uint32_t mode, void *data);
// What the driver registered with the device that v is the node of, or NULL if the device
// is not one of those with these operations.
void *dev_data(const struct vnode *v, const struct file_ops *ops);
// Gives a device to the user and group that the running process acts as, and to nobody else.
int dev_give(const char *name);
// Points a file that has just been opened on a device node at the device's driver.
int dev_open(struct vnode *v, struct file *f);

#endif
