#ifndef PIMIX_FS_DEV_H
#define PIMIX_FS_DEV_H

#include "fs/vfs.h"

// Devices are files under /dev, which is a file system of its own in memory; a driver adds
// its device with dev_register() and from then on the device can be opened by name.

// Mounts /dev and adds the devices that need no hardware: null, zero and kmsg.
int dev_init(void);
// Adds a character device called name, readable and writable according to mode; data is
// what the driver finds in file->data when the device is opened.
int dev_register(const char *name, const struct file_ops *ops, uint32_t mode, void *data);
// Points a file that has just been opened on a device node at the device's driver.
int dev_open(struct vnode *v, struct file *f);

#endif
