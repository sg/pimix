#ifndef PIMIX_ABI_H
#define PIMIX_ABI_H

#include <stdint.h>

// The structures that pass between programs and the kernel, laid out without reference to any
// C library's headers so that the kernel and the library can be built apart.

struct pimix_timespec {
    int64_t sec;
    int32_t nsec;
    int32_t unused;
};

struct pimix_stat {
    uint32_t dev;
    uint32_t ino;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
    uint32_t blksize;
    uint64_t size;
    uint64_t blocks;
    struct pimix_timespec atime;
    struct pimix_timespec mtime;
    struct pimix_timespec ctime;
};

// What statfs() says of the file system a file is on.
struct pimix_statfs {
    // the size of a block, which the three counts after it are in
    uint32_t bsize;
    uint32_t flags;
    uint64_t blocks;
    uint64_t bfree;
    // free to a user who is not the superuser
    uint64_t bavail;
    // files there can be in all, and how many more
    uint64_t files;
    uint64_t ffree;
    uint32_t namemax;
    char type[12];
};

// Flags for mount(), with the values Linux gives them.
#define PIMIX_MS_RDONLY  0x0001
#define PIMIX_MS_REMOUNT 0x0020
#define PIMIX_MS_BIND    0x1000

// getdents() fills its buffer with these, each reclen bytes long and a multiple of 4.
struct pimix_dirent {
    uint32_t ino;
    uint16_t reclen;
    uint8_t type;
    char name[];
};

#define PIMIX_PATH_MAX   1024
#define PIMIX_NAME_MAX   255

// The values below are the ones picolibc's headers give the same names without the prefix,
// which the C library checks when it is built, so that it can pass them through unchanged.
#define PIMIX_O_ACCMODE   0x0003
#define PIMIX_O_RDONLY    0x0000
#define PIMIX_O_WRONLY    0x0001
#define PIMIX_O_RDWR      0x0002
#define PIMIX_O_APPEND    0x0400
#define PIMIX_O_CREAT     0x0040
#define PIMIX_O_TRUNC     0x0200
#define PIMIX_O_EXCL      0x0800
#define PIMIX_O_NONBLOCK  0x4000
#define PIMIX_O_NOCTTY    0x8000
#define PIMIX_O_CLOEXEC   0x40000
#define PIMIX_O_NOFOLLOW  0x100000
#define PIMIX_O_DIRECTORY 0x200000

#define PIMIX_F_DUPFD     0
#define PIMIX_F_GETFD     1
#define PIMIX_F_SETFD     2
#define PIMIX_F_GETFL     3
#define PIMIX_F_SETFL     4
#define PIMIX_F_DUPFD_CLOEXEC 14
#define PIMIX_FD_CLOEXEC  1

// The type of a directory entry, which is the type bits of its mode shifted right by 12.
#define PIMIX_DT_FIFO     1
#define PIMIX_DT_CHR      2
#define PIMIX_DT_DIR      4
#define PIMIX_DT_BLK      6
#define PIMIX_DT_REG      8
#define PIMIX_DT_LNK      10

#define PIMIX_CLOCK_REALTIME  1
#define PIMIX_CLOCK_MONOTONIC 4

// For the calls that take a directory to look a path up from: in place of the descriptor, the
// current directory; and what they take as flags. The values are picolibc's.
#define PIMIX_AT_FDCWD            (-2)
#define PIMIX_AT_EACCESS          0x01
#define PIMIX_AT_SYMLINK_NOFOLLOW 0x02
#define PIMIX_AT_SYMLINK_FOLLOW   0x04
#define PIMIX_AT_REMOVEDIR        0x08
// with an empty path, the call is about the open file itself
#define PIMIX_AT_EMPTY_PATH       0x10

// In the nanoseconds of a time passed to utimensat(): set this time to now, or leave it alone.
#define PIMIX_UTIME_NOW  (-1)
#define PIMIX_UTIME_OMIT (-2)

#define PIMIX_HOST_NAME_MAX 64

// What reboot() can do with the machine: start it again, stop it with the power on, switch
// the power off, or start it as the USB drive that takes a new system.
#define PIMIX_REBOOT_RESTART   0
#define PIMIX_REBOOT_HALT      1
#define PIMIX_REBOOT_POWER_OFF 2
#define PIMIX_REBOOT_BOOTSEL   3
// how many files a process may have open, and how large its arguments and environment may be
#define PIMIX_OPEN_MAX      32
#define PIMIX_ARG_MAX       32768

// Signals, numbered as Linux numbers them. A set of them is a word with bit n for signal n.
#define PIMIX_NSIG      32
#define PIMIX_SIGHUP    1
#define PIMIX_SIGINT    2
#define PIMIX_SIGQUIT   3
#define PIMIX_SIGILL    4
#define PIMIX_SIGTRAP   5
#define PIMIX_SIGABRT   6
#define PIMIX_SIGBUS    7
#define PIMIX_SIGFPE    8
#define PIMIX_SIGKILL   9
#define PIMIX_SIGUSR1   10
#define PIMIX_SIGSEGV   11
#define PIMIX_SIGUSR2   12
#define PIMIX_SIGPIPE   13
#define PIMIX_SIGALRM   14
#define PIMIX_SIGTERM   15
#define PIMIX_SIGSTKFLT 16
#define PIMIX_SIGCHLD   17
#define PIMIX_SIGCONT   18
#define PIMIX_SIGSTOP   19
#define PIMIX_SIGTSTP   20
#define PIMIX_SIGTTIN   21
#define PIMIX_SIGTTOU   22
#define PIMIX_SIGURG    23
#define PIMIX_SIGXCPU   24
#define PIMIX_SIGXFSZ   25
#define PIMIX_SIGVTALRM 26
#define PIMIX_SIGPROF   27
#define PIMIX_SIGWINCH  28
#define PIMIX_SIGIO     29
#define PIMIX_SIGPWR    30
#define PIMIX_SIGSYS    31

// What a process has happen when a signal arrives: handler is one of these or the address of a
// function, which is called with the signal's number and returns to restorer, code in the C
// library that makes the sigreturn system call.
#define PIMIX_SIG_DFL 0
#define PIMIX_SIG_IGN 1

#define PIMIX_SA_NOCLDSTOP 0x01
#define PIMIX_SA_RESETHAND 0x04
#define PIMIX_SA_RESTART   0x08
#define PIMIX_SA_SIGINFO   0x10
#define PIMIX_SA_NODEFER   0x40

struct pimix_sigaction {
    uint32_t handler;
    uint32_t mask;
    uint32_t flags;
    uint32_t restorer;
};

// how sigprocmask() changes the set of blocked signals
#define PIMIX_SIG_SETMASK 0
#define PIMIX_SIG_BLOCK   1
#define PIMIX_SIG_UNBLOCK 2

// options for waitpid(), and how it reports a child that has stopped or been continued
#define PIMIX_WNOHANG    1
#define PIMIX_WUNTRACED  2
#define PIMIX_WCONTINUED 4

// What times() reports, in ticks of which there are this many a second: the time the
// process has run, and that of its children that have ended and been waited for.
#define PIMIX_CLK_TCK 100

struct pimix_tms {
    uint32_t self;
    uint32_t children;
};

struct pimix_utsname {
    char sysname[PIMIX_HOST_NAME_MAX + 1];
    char nodename[PIMIX_HOST_NAME_MAX + 1];
    char release[PIMIX_HOST_NAME_MAX + 1];
    char version[PIMIX_HOST_NAME_MAX + 1];
    char machine[PIMIX_HOST_NAME_MAX + 1];
};

// Terminals. The structures and the values of the flags are picolibc's, which has the same
// names without the prefix.
#define PIMIX_NCCS 11

struct pimix_termios {
    uint32_t iflag;
    uint32_t oflag;
    uint32_t cflag;
    uint32_t lflag;
    uint8_t cc[PIMIX_NCCS];
    uint32_t ispeed;
    uint32_t ospeed;
};

struct pimix_winsize {
    uint16_t row;
    uint16_t col;
};

#define PIMIX_VEOF   0
#define PIMIX_VEOL   1
#define PIMIX_VERASE 2
#define PIMIX_VINTR  3
#define PIMIX_VKILL  4
#define PIMIX_VMIN   5
#define PIMIX_VQUIT  6
#define PIMIX_VSTART 7
#define PIMIX_VSTOP  8
#define PIMIX_VSUSP  9
#define PIMIX_VTIME  10

#define PIMIX_ICRNL  0x0002
#define PIMIX_IGNCR  0x0008
#define PIMIX_INLCR  0x0020
#define PIMIX_ISTRIP 0x0080
#define PIMIX_IXON   0x0400
#define PIMIX_OPOST  0x0001
#define PIMIX_ONLCR  0x0002
#define PIMIX_CS8    0x0008
#define PIMIX_CREAD  0x0020
#define PIMIX_CLOCAL 0x0200
#define PIMIX_ECHO   0x0001
#define PIMIX_ECHOE  0x0002
#define PIMIX_ECHOK  0x0004
#define PIMIX_ECHONL 0x0008
#define PIMIX_ICANON 0x0010
#define PIMIX_IEXTEN 0x0020
#define PIMIX_ISIG   0x0040
#define PIMIX_NOFLSH 0x0080
#define PIMIX_TOSTOP 0x0100

// The requests ioctl() takes on a terminal. TCSETS changes the settings at once; the two
// after it first wait for output to be sent, and the second also throws away unread input.
#define PIMIX_TIOCGWINSZ 0x5401
#define PIMIX_TIOCSWINSZ 0x5402
#define PIMIX_TCGETS     0x5410
#define PIMIX_TCSETS     0x5411
#define PIMIX_TCSETSW    0x5412
#define PIMIX_TCSETSF    0x5413
// throws away what has been received but not read (1), what has been written but not sent
// (2), or both (3), given as the argument itself
#define PIMIX_TCFLSH     0x5414
#define PIMIX_TCDRAIN    0x5415
// stores the number of bytes that can be read at once in an int
#define PIMIX_FIONREAD   0x5416
// the terminal's foreground process group, as a pid_t
#define PIMIX_TIOCGPGRP  0x5417
#define PIMIX_TIOCSPGRP  0x5418
// makes the terminal the controlling terminal of the caller, which must lead a session
#define PIMIX_TIOCSCTTY  0x5419
#define PIMIX_TIOCNOTTY  0x541a
#define PIMIX_TIOCGSID   0x541b
// On what /dev/ptmx gave: stores in a uint32_t the number N of the /dev/pts/N that is the
// other end.
#define PIMIX_TIOCGPTN   0x5430
// For the PicoCalc's own screen: the font of all its terminals, given as a struct
// pimix_vt_font; one with no glyphs brings back the font the system starts with.
#define PIMIX_VTSETFONT  0x5680
// the colours of text that no colour has been asked for, as a struct pimix_vt_colours
#define PIMIX_VTGETCOLOURS 0x5681
#define PIMIX_VTSETCOLOURS 0x5682

// The requests ioctl() takes on a block device, which is a whole SD card or a partition of
// one. The first stores the device's size in bytes in a uint64_t, the second the size of a
// sector in an int, and the third the sector of the whole device at which a partition starts
// in a uint32_t.
#define PIMIX_BLKGETSIZE64 0x4200
#define PIMIX_BLKSSZGET    0x4201
#define PIMIX_BLKGETSTART  0x4202
// reads the partition table again, on a whole device none of whose partitions is mounted
#define PIMIX_BLKRRPART    0x4203
// writes what is waiting to be written, and forgets what has been read
#define PIMIX_BLKFLSBUF    0x4204

// On /dev/kmsg, open for writing: whether the kernel's messages are shown on the console, or only
// logged. The argument is 1 or 0, not a pointer.
#define PIMIX_KMSG_CONSOLE 0x4b00

// What a read of /dev/kbd gives, any number of them at a time: what a key of the PicoCalc's
// keyboard did and which key. While a program has the device open the keys type nothing at
// the terminals; the power key, Ctrl+Alt+Del and Alt with F1 to F4 still do what they do.
// A key that types a character has that character for its code, with Shift already applied
// to it, and the others have the codes below.
#define PIMIX_KEY_PRESSED  1
#define PIMIX_KEY_HELD     2
#define PIMIX_KEY_RELEASED 3

struct pimix_key_event {
    uint8_t what;
    uint8_t key;
};

#define PIMIX_KEY_BACKSPACE 0x08
#define PIMIX_KEY_TAB       0x09
#define PIMIX_KEY_ENTER     0x0a
#define PIMIX_KEY_F1        0x81
#define PIMIX_KEY_F2        0x82
#define PIMIX_KEY_F3        0x83
#define PIMIX_KEY_F4        0x84
#define PIMIX_KEY_F5        0x85
#define PIMIX_KEY_F6        0x86
#define PIMIX_KEY_F7        0x87
#define PIMIX_KEY_F8        0x88
#define PIMIX_KEY_F9        0x89
#define PIMIX_KEY_F10       0x90
#define PIMIX_KEY_POWER     0x91
#define PIMIX_KEY_ALT       0xa1
#define PIMIX_KEY_SHIFT_L   0xa2
#define PIMIX_KEY_SHIFT_R   0xa3
#define PIMIX_KEY_SYM       0xa4
#define PIMIX_KEY_CTRL      0xa5
#define PIMIX_KEY_ESC       0xb1
#define PIMIX_KEY_LEFT      0xb4
#define PIMIX_KEY_UP        0xb5
#define PIMIX_KEY_DOWN      0xb6
#define PIMIX_KEY_RIGHT     0xb7
#define PIMIX_KEY_CAPS      0xc1
#define PIMIX_KEY_BREAK     0xd0
#define PIMIX_KEY_INSERT    0xd1
#define PIMIX_KEY_HOME      0xd2
#define PIMIX_KEY_DEL       0xd4
#define PIMIX_KEY_END       0xd5
#define PIMIX_KEY_PAGE_UP   0xd6
#define PIMIX_KEY_PAGE_DOWN 0xd7

// The requests ioctl() takes on /dev/i2c0, the I2C bus on pins 4 (SDA) and 5 (SCL) of the
// header. PIMIX_I2C_TRANSFER writes bytes to the device at a 7-bit address and then reads
// bytes from it, either part left out if its count is 0; the read follows the write with a
// new start unless PIMIX_I2C_STOP_BETWEEN asks for a stop first. It fails with ENXIO if no
// device answers at the address. PIMIX_I2C_SPEED takes a uint32_t, the bits a second: 100000
// when the device is opened.
#define PIMIX_I2C_TRANSFER     0x4900
#define PIMIX_I2C_SPEED        0x4901
#define PIMIX_I2C_STOP_BETWEEN 1

struct pimix_i2c_transfer {
    uint16_t address;
    uint16_t flags;
    const uint8_t *write;
    uint32_t write_bytes;
    uint8_t *read;
    uint32_t read_bytes;
};

// The requests ioctl() takes on /dev/audio. Samples written to it are played at 8000 a
// second, 8 bits each without a sign, on both sides, until a struct pimix_audio_format says
// otherwise: 4000 to 48000 a second, 8 bits or 16 with a sign and the low byte first, and
// 1 or 2 channels, the left first. PIMIX_AUDIO_DRAIN waits until everything written has been
// played, as closing the device also does.
#define PIMIX_AUDIO_SETFMT 0x4100
#define PIMIX_AUDIO_GETFMT 0x4101
#define PIMIX_AUDIO_DRAIN  0x4102

struct pimix_audio_format {
    uint32_t rate;
    uint32_t bits;
    uint32_t channels;
};

// The request ioctl() takes on the screen's pixels, /dev/fb0: stores its size in a struct
// pimix_fb_info. A pixel is 16 bits, low byte first: 5 of red, 6 of green and 5 of blue,
// red in the highest. The file is the rows from the top, each from the left.
#define PIMIX_FBGETINFO  0x4600

struct pimix_fb_info {
    uint32_t width;
    uint32_t height;
    uint32_t bits_per_pixel;
    uint32_t row_bytes;
};

// The request ioctl() takes on a pin, /dev/gpio/N: waits until the pin's level changes in one
// of the ways given in a struct pimix_gpio_wait, for at most timeout_ms milliseconds, or for
// ever if that is 0, and stores the level the pin then has. It fails with ETIMEDOUT if the
// time runs out.
#define PIMIX_GPIOWAIT   0x4700
#define PIMIX_GPIO_RISE  1
#define PIMIX_GPIO_FALL  2

struct pimix_gpio_wait {
    uint32_t edges;
    uint32_t timeout_ms;
    uint32_t level;
};

// Glyphs for the characters from first to first + count - 1: for each, height bytes, one for
// each row from the top, whose bit 7 is the leftmost of the width pixels.
struct pimix_vt_font {
    uint8_t width;
    uint8_t height;
    uint8_t first;
    uint8_t reserved;
    uint32_t count;
    const uint8_t *rows;
};

// Each is one of the sixteen colours: 1 to 7 are red, green, yellow, blue, magenta, cyan and
// white, and 9 to 15 their brighter shades. 0, when they are set, is the one the system starts
// with. The two blacks are refused, as they could not be read.
struct pimix_vt_colours {
    uint8_t text;
    uint8_t bold;
};

// What spawn() does to the new process's open files before the program starts, in order.
#define PIMIX_SPAWN_CLOSE 1
#define PIMIX_SPAWN_DUP2  2
#define PIMIX_SPAWN_OPEN  3

struct pimix_spawn_action {
    uint32_t op;
    int32_t fd;
    // for DUP2: the descriptor to make a copy of fd at
    int32_t newfd;
    // for OPEN: the file to open as fd
    const char *path;
    uint32_t oflag;
    uint32_t mode;
};

#define PIMIX_SPAWN_ACTIONS_MAX 16

// What else spawn() changes in the new process, according to flags. The first three have the
// values of POSIX_SPAWN_SETPGROUP, POSIX_SPAWN_SETSIGDEF and POSIX_SPAWN_SETSIGMASK.
#define PIMIX_SPAWN_SETPGROUP 0x02
#define PIMIX_SPAWN_SETSIGDEF 0x10
#define PIMIX_SPAWN_SETSIGMASK 0x20
// the new process starts a session of its own
#define PIMIX_SPAWN_SETSID    0x80
// the new process's group becomes the foreground group of the terminal open as tty_fd in the
// caller, before the new program runs
#define PIMIX_SPAWN_TCSETPGRP 0x100
// The program is given `memory` bytes for heap and stack and not what its file asks for, unless
// it is a set-user-id or set-group-id program, which must not be made to run out.
#define PIMIX_SPAWN_MEMORY    0x200

struct pimix_spawn_attr {
    uint32_t flags;
    // the group to join, or 0 for a new group of its own
    int32_t pgroup;
    uint32_t sigmask;
    uint32_t sigdefault;
    int32_t tty_fd;
    uint32_t memory;
};

// What poll() is asked about each file and answers; the numbers are Linux's.
#define PIMIX_POLLIN   0x01
#define PIMIX_POLLPRI  0x02
#define PIMIX_POLLOUT  0x04
#define PIMIX_POLLERR  0x08
#define PIMIX_POLLHUP  0x10
#define PIMIX_POLLNVAL 0x20

struct pimix_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

// Sockets, with Linux's numbers. Addresses and ports are in network byte order.
#define PIMIX_AF_INET        2
#define PIMIX_SOCK_STREAM    1
#define PIMIX_SOCK_DGRAM     2
#define PIMIX_SOCK_RAW       3
#define PIMIX_SOCK_NONBLOCK  04000
#define PIMIX_SOCK_CLOEXEC   02000000
#define PIMIX_IPPROTO_IP     0
#define PIMIX_IPPROTO_ICMP   1
#define PIMIX_IPPROTO_TCP    6
#define PIMIX_IPPROTO_UDP    17
#define PIMIX_SOL_SOCKET     1
#define PIMIX_SO_REUSEADDR   2
#define PIMIX_SO_TYPE        3
#define PIMIX_SO_ERROR       4
#define PIMIX_SO_BROADCAST   6
#define PIMIX_SO_KEEPALIVE   9
#define PIMIX_SO_RCVTIMEO    20
#define PIMIX_SO_SNDTIMEO    21
#define PIMIX_IP_TTL         2
#define PIMIX_TCP_NODELAY    1
#define PIMIX_MSG_PEEK       0x02
#define PIMIX_MSG_DONTWAIT   0x40
#define PIMIX_MSG_NOSIGNAL   0x4000
#define PIMIX_SHUT_RD        0
#define PIMIX_SHUT_WR        1
#define PIMIX_SHUT_RDWR      2

struct pimix_sockaddr_in {
    uint16_t family;
    uint16_t port;
    uint32_t addr;
    uint8_t zero[8];
};

// The requests ioctl() takes on /dev/wlan0, the radio.
//
// PIMIX_WIFI_SCAN fills a struct pimix_wifi_scan: up to `max` networks at `found`, strongest
// first, and how many in `count`. PIMIX_WIFI_JOIN takes a struct pimix_wifi_join and returns
// when the network has been joined and has given an address, or with ENOENT if no network has
// that name, EACCES if the key is wrong, ETIMEDOUT after `timeout_ms`. PIMIX_WIFI_LEAVE takes
// nothing. PIMIX_WIFI_STATUS fills a struct pimix_wifi_status. PIMIX_NET_GETIF fills a struct
// pimix_net_if and PIMIX_NET_SETIF takes one: with `dhcp` set the addresses are asked for
// from the network, and otherwise they are the ones given.
#define PIMIX_WIFI_SCAN     0x5700
#define PIMIX_WIFI_JOIN     0x5701
#define PIMIX_WIFI_LEAVE    0x5702
#define PIMIX_WIFI_STATUS   0x5703
#define PIMIX_NET_GETIF     0x5710
#define PIMIX_NET_SETIF     0x5711

#define PIMIX_WIFI_SSID_MAX 32
#define PIMIX_WIFI_KEY_MAX  64

struct pimix_wifi_network {
    char ssid[PIMIX_WIFI_SSID_MAX + 1];
    uint8_t bssid[6];
    uint8_t channel;
    // whether it asks for a key
    uint8_t secure;
    int16_t rssi;
};

struct pimix_wifi_scan {
    struct pimix_wifi_network *found;
    uint32_t max;
    uint32_t count;
};

struct pimix_wifi_join {
    char ssid[PIMIX_WIFI_SSID_MAX + 1];
    // empty for a network that asks for none
    char key[PIMIX_WIFI_KEY_MAX + 1];
    // how the key is used: one of PIMIX_WIFI_WPA2 and the rest, or 0 for WPA2
    uint32_t security;
    uint32_t timeout_ms;
};

#define PIMIX_WIFI_WPA       1
#define PIMIX_WIFI_WPA2      2
#define PIMIX_WIFI_WPA3      3
#define PIMIX_WIFI_WPA2_WPA  4
#define PIMIX_WIFI_WPA3_WPA2 5

#define PIMIX_WIFI_DOWN     0
#define PIMIX_WIFI_JOINING  1
#define PIMIX_WIFI_NO_IP    2
#define PIMIX_WIFI_UP       3

struct pimix_wifi_status {
    // one of PIMIX_WIFI_DOWN and the rest, or -1 if the radio does not answer
    int32_t state;
    char ssid[PIMIX_WIFI_SSID_MAX + 1];
    uint8_t mac[6];
    int32_t rssi;
};

struct pimix_net_if {
    uint32_t addr;
    uint32_t mask;
    uint32_t gateway;
    uint32_t dns[2];
    uint32_t dhcp;
};

#endif
