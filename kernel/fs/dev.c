#include "fs/dev.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "core/cred.h"
#include "core/kprintf.h"
#include "fs/poll.h"
#include "fs/tmpfs.h"

#define DEV_MAX 64

static struct {
    const struct file_ops *ops;
    void *data;
} devices[DEV_MAX];
static unsigned device_count;

static int add(const char *name, const struct file_ops *ops, uint32_t mode, void *data)
{
    char path[5 + PIMIX_NAME_MAX + 1] = "/dev/";

    if (device_count == DEV_MAX)
        return -ENOSPC;
    if (strlen(name) > PIMIX_NAME_MAX)
        return -ENAMETOOLONG;
    strcpy(path + 5, name);
    // a name such as gpio/4 has its directory made the first time one is asked for
    for (char *slash = strchr(path + 5, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = 0;
        int made = vfs_mkdir(path, 0755);

        *slash = '/';
        if (made && made != -EEXIST)
            return made;
    }

    // a device's number is its place in the table plus one, so that 0 is never a device
    int err = vfs_mknod(path, mode, device_count + 1);
    if (err)
        return err;
    devices[device_count].ops = ops;
    devices[device_count].data = data;
    device_count++;
    return 0;
}

long dev_read_text(struct file *f, void *buf, size_t n, const char *text)
{
    size_t len = strlen(text);

    if (f->offset >= len)
        return 0;
    if (n > len - f->offset)
        n = len - (size_t)f->offset;
    memcpy(buf, text + f->offset, n);
    f->offset += n;
    return (long)n;
}

int dev_register(const char *name, const struct file_ops *ops, uint32_t mode, void *data)
{
    return add(name, ops, S_IFCHR | (mode & 0777), data);
}

int dev_register_block(const char *name, const struct file_ops *ops, uint32_t mode, void *data)
{
    return add(name, ops, S_IFBLK | (mode & 0777), data);
}

void *dev_data(const struct vnode *v, const struct file_ops *ops)
{
    if (v->rdev == 0 || v->rdev > device_count || devices[v->rdev - 1].ops != ops)
        return NULL;
    return devices[v->rdev - 1].data;
}

int dev_give(const char *name)
{
    char path[5 + PIMIX_NAME_MAX + 1] = "/dev/";
    struct vnode *v;

    strncat(path, name, PIMIX_NAME_MAX);

    int err = vfs_lookup(path, 1, &v);

    if (err)
        return err;
    v->uid = cred_current()->euid;
    v->gid = cred_current()->egid;
    v->mode = (v->mode & S_IFMT) | S_IRUSR | S_IWUSR;
    vnode_put(v);
    return 0;
}

int dev_open(struct vnode *v, struct file *f)
{
    if (v->rdev == 0 || v->rdev > device_count)
        return -ENXIO;
    f->ops = devices[v->rdev - 1].ops;
    f->data = devices[v->rdev - 1].data;
    return f->ops->open ? f->ops->open(f) : 0;
}

static long null_read(struct file *f, void *buf, size_t n)
{
    (void)f;
    (void)buf;
    (void)n;
    return 0;
}

static long discard_write(struct file *f, const void *buf, size_t n)
{
    (void)f;
    (void)buf;
    return (long)n;
}

static long zero_read(struct file *f, void *buf, size_t n)
{
    (void)f;
    memset(buf, 0, n);
    return (long)n;
}

// Reading gives the kernel's messages from the oldest still kept, and ends where they end;
// writing adds one. poll() waits for there to be more.
static long kmsg_read(struct file *f, void *buf, size_t n)
{
    uint32_t pos = (uint32_t)f->offset;
    size_t got = klog_read(&pos, buf, n);

    f->offset = pos;
    return (long)got;
}

static long kmsg_write(struct file *f, const void *buf, size_t n)
{
    (void)f;
    for (size_t done = 0; done < n; done += 200)
        kprintf("%.*s", (int)(n - done < 200 ? n - done : 200), (const char *)buf + done);
    return (long)n;
}

static unsigned kmsg_poll(struct file *f)
{
    return ((uint32_t)f->offset != klog_end() ? PIMIX_POLLIN : 0) | PIMIX_POLLOUT;
}

static int kmsg_ioctl(struct file *f, unsigned long request, void *arg)
{
    if (request != PIMIX_KMSG_CONSOLE)
        return -ENOTTY;
    if ((f->flags & PIMIX_O_ACCMODE) == PIMIX_O_RDONLY)
        return -EBADF;
    klog_to_console(arg != NULL);
    return 0;
}

static void kmsg_grew(int now)
{
    if (!now)
        poll_notify();
}

static const struct file_ops null_ops = { .read = null_read, .write = discard_write };
static const struct file_ops zero_ops = { .read = zero_read, .write = discard_write };
static const struct file_ops kmsg_ops = { .read = kmsg_read, .write = kmsg_write, .poll = kmsg_poll, .ioctl = kmsg_ioctl };

int dev_init(void)
{
    struct mount *m = tmpfs_create();
    int err;

    if (!m)
        return -ENOMEM;
    err = vfs_mkdir("/dev", 0755);
    if (err && err != -EEXIST)
        return err;
    err = vfs_mount(m, "/dev");
    if (!err)
        err = dev_register("null", &null_ops, 0666, NULL);
    if (!err)
        err = dev_register("zero", &zero_ops, 0666, NULL);
    if (!err)
        err = dev_register("kmsg", &kmsg_ops, 0644, NULL);
    if (!err)
        klog_listen(kmsg_grew);
    return err;
}
