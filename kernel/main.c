#include "core/banner.h"
#include "core/fault.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/ktime.h"
#include "core/memmap.h"
#include "core/mpu.h"
#include "core/pmem.h"
#include "core/process.h"
#include "core/program.h"
#include "core/sysinfo.h"
#include "core/signal.h"
#include "core/sched.h"
#include "block/bcache.h"
#include "drivers/adc.h"
#include "drivers/audio.h"
#include "drivers/chipdev.h"
#include "drivers/gpio.h"
#include "drivers/i2cdev.h"
#include "drivers/pwmdev.h"
#include "drivers/ram0.h"
#include "drivers/kbc.h"
#include "drivers/pins.h"
#include "drivers/sd.h"
#include "drivers/uart.h"
#include "fs/bootfs.h"
#include "fs/dev.h"
#include "fs/ext2.h"
#include "fs/fat.h"
#include "fs/logdev.h"
#include "fs/procfs.h"
#include "fs/tmpfs.h"
#include "fs/vfs.h"
#include "net/net.h"
#include "tty/tty.h"
#include "tty/fb.h"
#include "tty/pty.h"
#include "tty/vt.h"

extern const uint8_t bootfs_start[], bootfs_end[];

#ifdef PIMIX_TEST_DEVICES
// For the tests of the whole system: writing to /dev/panic stops the kernel as a fault in it
// would, which is otherwise not to be had from a program.
static long panic_write(struct file *f, const void *buf, size_t n)
{
    (void)f;
    (void)buf;
    kpanic("asked for with %u bytes written to /dev/panic", (unsigned)n);
}

static const struct file_ops panic_ops = { .write = panic_write };
#endif

// The first task: makes the files the system starts with and starts init.
static void boot(void *arg)
{
    static const char *const argv[] = { "init", NULL };
    static const char *const envp[] = { NULL };

    (void)arg;
    vfs_init();
    int err = vfs_mount(tmpfs_create(), "/");
    if (!err)
        err = bootfs_unpack(bootfs_start, (size_t)(bootfs_end - bootfs_start));
    if (!err)
        err = dev_init();
    if (!err)
        err = logdev_init();
    if (!err)
        err = proc_init();
    if (!err) {
        program_init();
        sysinfo_init();
        pins_init();
    }
    if (!err)
        err = vfs_register_fs(&tmpfs_type);
    if (!err)
        err = vfs_register_fs(&ext4_type);
    if (!err)
        err = vfs_register_fs(&ext2_type);
    if (!err)
        err = vfs_register_fs(&fat_type);
    if (err)
        kpanic("the file system could not be set up: %d", err);

    struct tty *serial = uart_tty_init();
    err = tty_register(serial, "ttyS0");
    if (!err)
        err = vt_init();
    if (!err)
        err = fb_init();
    if (!err)
        err = tty_register_console(serial, vt_tty(0));
    if (!err)
        err = tty_register_controlling();
    if (err)
        kpanic("the terminals could not be made devices: %d", err);
    // the system runs from the serial port alone if the keyboard's controller does not answer
    if (kbc_init() == 0)
        keyboard_init();
    err = bcache_init();
    if (!err)
        err = sd_init();
    if (err)
        kprintf("sd0: the SD card cannot be used: error %d\n", -err);
    else
        bcache_start(vfs_tick);
    err = gpio_dev_init();
    if (!err)
        err = adc_dev_init();
    if (!err)
        err = chipdev_init();
    if (!err)
        err = audio_init();
    if (!err)
        err = pwm_dev_init();
    if (!err)
        err = i2c_dev_init();
    if (!err)
        err = uart1_init();
    if (!err)
        err = ram0_init();
    if (!err)
        err = pty_init();
    if (err)
        kprintf("some devices could not be added: error %d\n", -err);
    net_init();
#ifdef PIMIX_TEST_DEVICES
    dev_register("panic", &panic_ops, 0200, NULL);
#endif

    // init inherits these as its standard input, output and error, and so does all it starts
    for (int fd = 0; fd < 3; fd++)
        if (vfs_open("/dev/console", PIMIX_O_RDWR, 0) != fd)
            kpanic("the console could not be opened");
    int pid = process_spawn("/bin/init", argv, envp, NULL, 0, NULL);
    if (pid < 0)
        kpanic("/bin/init could not be started: %d", pid);
    process_make_init(pid);
    for (int fd = 0; fd < 3; fd++)
        vfs_close(fd);
}

int main(void)
{
    memmap_init();
    uart_console_init();
    fault_init();
    banner_print("");

    ktime_init();
    kmem_init();
    pmem_init(pool_base, pool_size);
    kprintf("sram: %u KB for the kernel heap\n", (unsigned)(kmem_total() / 1024));

    sched_init();
    process_init();
    signal_init();
    mpu_init();
    kthread_create("boot", boot, NULL, PRIO_KERNEL, KSTACK_SIZE);
    sched_start();
}
