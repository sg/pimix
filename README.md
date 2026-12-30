# Pimix

Pimix is a Unix-like operating system for the [PicoCalc](https://www.clockworkpi.com/picocalc) with
a Pimoroni Pico Plus 2W board (RP2350B, 16 MB flash, 8 MB PSRAM). It has a preemptive kernel with
protected processes, virtual terminals, users and permissions, ext4, ext2 and FAT file systems, and a
TCP/IP network stack. On top of that it has a POSIX-style shell, about 150 commands, manual
pages, the vi and kilo text editors, SSH, and a C compiler that runs on the device.

If you know your way around a Linux terminal, most of it will be familiar. This page covers how to
install it and where it differs. On the device, `man COMMAND` has the details.

## Hardware

- A PicoCalc with a **Pimoroni Pico Plus 2W**
- An SD card of 1 GB or more. Pimix starts without one, but everything outside the card is held in
  memory, so changes won't persist across reboots.

There is also a build for the Raspberry Pi Pico 2W. It has only been tested on
[picocalc-sim](https://github.com/sg/picocalc-sim), and not on a real board yet.

The same builds should also run on the boards without a W, the Pico Plus 2 and the Pico 2, just without
networking. That has only been tried on picocalc-sim too.

| | Pico Plus 2W | Pico 2W |
| --- | --- | --- |
| Memory for programs | 8 MB | 304 KB |
| C compiler on the device | yes | no |
| Largest file in `vi` | about 975 KB | about 48 KB |
| Largest file in `kilo` | about 600 KB | about 40 KB |
| SSH logins at a time | 4 | 2, usually with memory for one shell |
| `/dev/ram0` (the mainboard's PSRAM) | free for you to use | used for `/tmp` and scrollback |

## Installing

Ready-made files are on the [releases page](https://github.com/sg/pimix/releases). The commands below use
the paths of a build from source.

### 1. The firmware

It's recommended to use pelrun's [UF2 Loader](https://github.com/pelrun/uf2loader), and just copy
`build/pimix-pim2w.uf2` to the SD card's `pico2-apps` directory.

Otherwise, to flash it directly, hold down the BOOT button on the Pico board while you plug its USB
port into your computer, and copy `build/pimix-pim2w.uf2` to the drive that appears. To update later,
`reboot -b` gets you back to that drive without having to push the BOOT button.

### 2. The SD card

**This erases the card**, except for the uf2loader's files. On a Linux PC, where `sdX` is the whole
card:

```sh
sudo tools/make-card.sh /dev/sdX
```

Later, when updating to a new release, `sudo tools/make-card.sh --update /dev/sdX` replaces the UF2 and Pimix's
files in `/usr`, and leaves yours alone. On Windows or macOS, write `build/card.img` to the card with
Raspberry Pi Imager or balenaEtcher instead. That erases everything, so copy the uf2loader's files back
afterwards.

The second partition is ext4. Add `-t ext2` to make it ext2 instead.

To update on the PicoCalc, run `pimix-update` as root with WiFi joined. It installs the latest release
from GitHub, and keeps the old UF2 in case the new one doesn't load.

To install a build of your own the same way, copy `build/pimix-pim2w-update.tar` to `/home` with `scp`
or FTP, run `tar -C / -xf /home/pimix-pim2w-update.tar && poweroff`, and start the new UF2 from the
uf2loader.

The card has an MBR partition table with two partitions:

| Partition | Type | Mounted at | Holds |
| --- | --- | --- | --- |
| `/dev/sd0p1` | FAT32 | `/mnt/fat` | files to share with a PC, and the uf2loader's files if you use it |
| `/dev/sd0p2` | ext4 | `/mnt/sd` | `etc`, `root`, `usr`, `home` and `var`, which are bind-mounted on `/etc`, `/root`, `/usr`, `/home` and `/var` |

ext2 and ext3 also work. On the Pico Plus 2 W, ext4 and ext3 recover from a power cut without a full check.

### 3. Keep `/etc` and `/root` on the card

The firmware's `/etc` and `/root` are in memory and start afresh at every boot. If the card doesn't
have `/etc` and `/root` directories, on bootup Pimix will offer to copy them to the card from the
firmware. After a firmware update, files in the card's `/etc` that haven't been modified by the user
are updated, and new versions of those that have been user-modified are copied and saved as `.new`.

## The console

The screen has four virtual terminals, `tty0` to `tty3`, of 53 columns by 40 rows. The USB-C port is
a fifth, `ttyS0`, at 115200 baud with flow control off:

```sh
picocom -b 115200 --flow n /dev/ttyUSB0
```

A serial line can't report the size of your window, so set it with `stty rows 40 cols 100`.
`/etc/ttys` says which terminals get a shell, and whether they ask for a login first.

| Key | What it does |
| --- | --- |
| Alt+F1 to Alt+F4 | Switches virtual terminal |
| Ctrl+Up, Ctrl+Down | Scrolls back and forward through 1024 lines (Esc returns) |
| Shift+Up, Shift+Down | Page Up, Page Down |
| Ctrl+Alt+Del | Restarts |
| Power key | Shuts down and switches off |

`setcolor`, `setfont` and `backlight` change how the screen looks, until the next restart. Put them in
`~/.profile` to have them every time.

## The shell and commands

`/bin/sh` was written for Pimix. It has job control, functions, here-documents, arithmetic and
aliases, along with line editing, a history that is saved, Ctrl+R search and Tab completion.
`getopts`, `ulimit` and `!` history expansion haven't been implemented.

The core utilities are [sbase](https://core.suckless.org/sbase/)'s, so expect the POSIX options and few
of GNU's. Some of the less common commands, such as `ed` and `make`, are in `/usr/bin` on the card.
`man -k WORD` searches the manual pages. For looking at the system there are `ps`, `free`,
`df`, `dmesg`, `netstat` and `/proc`.

`lua` runs Lua 5.5 scripts, or gives you a prompt with history and Tab completion; see `man lua`.

Logs are kept in `/var/log` on the card: `kernel`, `messages`, and `auth` for logins.

## Networking

The radio is 2.4 GHz only, and the network is IPv4 only.

```sh
wifi scan
wifi join MyNetwork     # asks for the key and remembers the network
ifconfig                # shows the address DHCP gave
ntpdate                 # sets the clock
```

At each boot, `/etc/rc.network` joins the remembered network and sets the clock.

Once you're connected, try `ping`, `wget` (for `http` and `https` addresses), `irc` (to chat), `ssh`,
`telnet` and `ftp`. To log in to the PicoCalc from another computer, set a password with `passwd` and
run `sshd &`. `telnetd`, `ftpd` and `httpd` are there too. To start a server at each boot, add it to
`/etc/rc.network` or uncomment its line there.

`dropbearkey` makes keys for `ssh`; those made by OpenSSH's `ssh-keygen` can't be used as they are.
`sshd` takes public keys from `~/.ssh/authorized_keys` in the usual format.

Files can be copied with `scp` and `sftp` from another computer while `sshd` is running, or with `scp`
from the PicoCalc:

```sh
scp notes.txt root@ADDRESS:/home
```

## Users and security

- **`root` has no password** to begin with, and the console starts a root shell without asking. An
  account without a password can't log in with one over the network. Set one with `passwd`, and add
  users with `adduser NAME`.
- **The WiFi key is stored as plain text** in `/etc/wifi.conf` on the SD card. Only root can read it,
  but so can anyone who puts the card in another computer.
- **Telnet and FTP network traffic is not encrypted**, including login passwords. Use `ssh` and `sshd` on a network you don't
  trust.

## Shutting down

Use `poweroff` or a *quick* press of the power key which will flush writes and unmount file systems
before powering off. Do not use a long hold of the power button as this will cut power to
the device unceremoniously and the file systems will not have time to unmount cleanly. On a running
system that you don't want to shut down, use `umount` on mounted file systems before you take the card out.
Disk writes are initially cached in memory and get flushed to the card within about five seconds, or
immediately if you run the `sync` command. After a power cut, ext4 on the Pico Plus 2 W recovers from its
journal at the next boot. With ext2, or on the Pico 2 W, `fsck.ext2` checks the partition and attempts to
repair it. Either way, files that were being written can be lost. The FAT32 partition is
checked at boot by `fsck.fat` if it wasn't cleanly unmounted. If it finds data that may belong to a damaged
file, it saves it as `FSCK0000.REC` and so on in the top directory of that partition. Damage that it can't
safely repair by itself leaves the partition read-only until you unmount it and run `fsck.fat /dev/sd0p1`.
See `man fsck.fat`.

## The clock

Since the PicoCalc doesn't have an RTC, the clock stops while the power is off. At boot it continues
from the last time stamp that was recorded in /var/lib/clock, until `ntpdate` or `date` corrects it. Pimix updates the
time stamp in /var/lib/clock every hour and every time `ntpupdate` runs. The intent is to prevent
files from being created with a time stamp earlier relative to existing files on the system. 

## The hardware

Devices are files in `/dev`, so the can be interacted with on the command line or in shell scripts:

```sh
gpio 4 1                # sets pin 4 of the header high
i2c                     # talks to devices on the I2C bus: see man i2c
cat /dev/battery        # the charge, and whether it is charging
echo 80 > /dev/backlight
play tune.wav
```

`/proc/pins` shows what each pin is being used for.

## Programming

On the Pico Plus 2W, `cc` compiles C on the device. It is a TinyCC fork for the Cortex-M33, with
Pimix's `ld` and `ar`, and picolibc as the C library.

```sh
cc -o hello hello.c
./hello
```

`make` is there as well; put `CC = cc` in the makefile. When porting programs, note that there is no
memory management unit. There is no `fork()`, so use `posix_spawn()` or `vfork()`, and a program's
heap and stack have a fixed size, which `cc -Wl,--memory,BYTES` sets.

To compile on a PC instead, use `tools/pimix-cc`, which takes GCC's options:

```sh
tools/pimix-cc -Os -o hello hello.c
```

## Building

On a Linux PC you need `git`, `cmake`, `make`, `ninja`, `python3`, `gcc`, `arm-none-eabi-gcc`,
`dosfstools`, `e2fsprogs`, and the [Pico SDK](https://github.com/raspberrypi/pico-sdk) 2.3.1, with
its submodules, in the folder `pico-sdk` next to this one.

```sh
third_party/fetch.sh    # once, to download what Pimix is built from
./build.sh card         # makes build/pimix-pim2w.uf2 and build/card.img
```

For the Pico 2W, use `PIMIX_BOARD=pico2w ./build.sh card`, which puts its files in `build-pico2w`.
`./build.sh test` runs the tests. Most of them need
[picocalc-sim](https://github.com/sg/picocalc-sim), built in the folder `picocalc_sim` next to this one.

The card image is 128 MB whatever the size of your card. To make a larger one, for example of 4 GB
with 1 GB of it for FAT32:

```sh
tools/mkcard -s 4000 -f 1000 build/card.img build/card
```

## License

Pimix is under the MIT license; see [LICENSE](LICENSE). It also contains software by other people, with
licenses of their own: see [THIRD_PARTY.md](THIRD_PARTY.md).
