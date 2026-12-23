# Pimix

A small Unix-like operating system for the [PicoCalc](https://www.clockworkpi.com/picocalc) fitted
with a Pimoroni Pico Plus 2 W (RP2350B, 16 MB flash, 8 MB PSRAM). There is also a build for the
Raspberry Pi Pico 2 W, with [less room](#the-two-boards).

## Status

Under construction. `build/pimix-pim2w.uf2` boots to a shell on the PicoCalc's own screen and keyboard
and to another on the serial port, with more than a hundred programs, keeps files on the SD card
and joins a WiFi network.
What exists so far:

- A kernel core: preemptive scheduler, timers, memory allocators, fault reports.
- Processes that run C programs in place from flash, with system calls and stack limits. Each
  can reach its own memory and nothing else, and cannot run what it wrote into its data.
- A file layer: an in-memory root file system unpacked from an archive in the firmware image,
  `/dev`, pipes, symbolic links.
- A C library for programs (picolibc plus Pimix's own layer) and `tools/pimix-cc` to build them.
- A terminal layer, with terminals on UART0 and on the PicoCalc's screen and keyboard: four of
  them on the screen, which take the escape sequences of a VT100 and the Linux console.
- The keyboard controller's other work: both backlights, the battery, the power key and
  switching off.
- Signals, process groups and sessions: Ctrl-C ends the program in the foreground, Ctrl-\\ does
  so less politely, and Ctrl-Z stops it until `fg` or `bg` continues it.
- `init`, a shell with job control, line editing, history and Tab completion, the utilities of
  [sbase](https://core.suckless.org/sbase/), and the kilo editor.
- Manual pages for every program, on the SD card, shown by `man` through the pager `more`.
- The SD card: the card and its partitions as devices, with a cache that writes behind; the
  ext2 and FAT file systems; `mount`, `umount` and `df`; `fdisk`, `mkfs.fat`, `mkfs.ext2` and
  `fsck.ext2`; files sent and received over the serial port with XMODEM.
- `/proc`, and `ps`, `free`, `dmesg` and `netstat`, which read it.
- The rest of the hardware as files under `/dev`: the header's pins as inputs and outputs,
  square waves, an I2C bus and a second serial port; the converter for voltages; sound; the
  screen's pixels and the keyboard's keys as they go down and up; the clock, random numbers
  and the watchdog; and the mainboard's PSRAM as a second disk.
- The network: the radio joined to a WiFi network, IPv4 with DHCP and DNS, sockets, `poll` and
  `select`, pseudo terminals; `wifi`, `ifconfig`, `ping`, `host`, `nc`, `netstat`, `telnet`,
  `wget`, `ftp` and `ntpdate`, and the servers `telnetd`, `ftpd` and `httpd`.
- Users: accounts with passwords, owners and modes that are enforced on every file and device,
  set-user-id programs, `login`, `su`, `passwd`, `adduser` and `id`.

- A C compiler on the device: `cc`, with the compiler, headers and libraries on the SD card,
  and Pimix's own `ld` and `ar`.

What is written anywhere but the SD card is in memory, and is lost at power-off.

All of it is tested in [picocalc-sim](#building). On a PicoCalc with a Pico Plus 2 W the system is
in use, though not every part of it has been tried there. The build for the Pico 2 W has not yet
been run on a board.

## Building

Needed on the build machine:

- `arm-none-eabi-gcc` (13.2 is what has been used), `cmake`, `make`, `git`, `python3`
- the Pico SDK 2.3.1 in `../pico-sdk`, or wherever `PICO_SDK_PATH` says
- a native `gcc` for the tests that run on the build machine
- picocalc-sim in `../picocalc_sim/build/picocalc-sim`, or wherever `PICOCALC_SIM` says, for the
  tests that run in the simulator, which start it with `--protection` so that memory protection
  is enforced as on the board; `PICOCALC_SIM_ARGS` adds options to every run of it, such as
  `--rp2350-rom A2` to test on the first RP2350s

```sh
third_party/fetch.sh    # once: clones picolibc, sbase and the C compiler at fixed versions
./build.sh              # builds build/pimix-pim2w.uf2 and the test firmware
./build.sh all          # builds for both boards, the Pico 2 W too
./build.sh card         # also builds the compiler, and makes build/card.img with it
./build.sh test         # builds all of it, then runs every test
./build.sh clean
```

`PIMIX_BOARD=pico2w` before any of these but `all` builds or tests for the Raspberry Pi Pico 2 W, in
`build-pico2w`, where the image is `pimix-pico2w.uf2`: see [The two boards](#the-two-boards).

What differs between the boards is in `boards/`: `board.h` for the kernel, and `memory` for how much
heap and stack each program is given. To see what programs really use, build with
`-DPIMIX_MEASURE=ON` in a directory of its own, and run the tests with `PIMIX_BUILD` set to that
directory and `PIMIX_MEASURED` to a file, which gets a line for each program that ends: its data,
heap, stack and kernel stack in bytes.

A program of your own is built with `tools/pimix-cc`, which takes the options of `gcc`:

```sh
tools/pimix-cc -Os -o hello hello.c
```

To have it in the image, build it in `user/CMakeLists.txt` with `pimix_program()`, as `init` is
built there, and add it to the files given to `stage.sh`. Files other than programs go under
`user/root`.

## Running on the PicoCalc

Install a UF2 the way any PicoCalc firmware is installed: from the SD card with the uf2loader, or
by holding BOOTSEL while connecting the board's own USB port and copying the file to the
drive that appears.

| File | What it is |
|---|---|
| `build/pimix-pim2w.uf2` | the system: it boots to a shell on the screen and one on the serial port |
| `build-pico2w/pimix-pico2w.uf2` | the system for a Raspberry Pi Pico 2 W |
| `build/tests/system/system_test.uf2` | the same with test programs and scripts added, under `/bin` and `/test` |
| `build/tests/kernel/kernel_test.uf2` | scheduler, timers and allocators under load, reporting once a second |
| `build/tests/proc/proc_test.uf2` | programs, system calls, files and memory protection |
| `build/trials/pic/trial_pic.uf2` | position-independent programs run from flash and from PSRAM |
| `build/trials/bench/trial_bench.uf2` | memory and flash timing measurements |

Each image is for its own board only.

### The two boards

The Pico 2 W has 4 MB of flash and no PSRAM. Its programs, its files in memory and the SD card's cache
share 304 KB of SRAM, of which about 160 KB is free when nothing is running. That holds the shell, the
utilities, `man` and the network's programs, with a pipeline of six commands beside `telnetd`, `httpd`
and someone logged in.

| | Pico Plus 2 W | Pico 2 W |
| --- | --- | --- |
| Memory for programs | 8 MB | 304 KB |
| `cc`, `ld` and `ar` | on the card | left out |
| `/tmp` and lines to scroll back to | in the board's memory | in the mainboard's PSRAM, which takes pins 2, 3 and 21 of the header (see [The mainboard's PSRAM](#the-mainboards-psram)) |
| Shells on the serial port and the screen's other terminals | there from the start | started when Enter is pressed there |
| Shells at once, those in `$(...)` and `(...) &` included | no limit that matters | about four besides the two in use |
| The largest file for `kilo` | about 600 KB | about 40 KB |
| The largest ext2 partition checked at start | about 40 GB | 512 MB; a larger one may be mounted so that it can only be read |
| `/dev/button`, and the supply's voltage in `/dev/adc/vsys` | yes | no |

A program from the card runs on the Pico 2 W if the whole of it, with its data, fits in what `free`
says is the largest piece. A command that there is no memory for says so and does nothing.

## Serial terminal

The console is UART0, which is the PicoCalc's USB-C port: 115200 baud, 8 data bits, no parity,
1 stop bit. On Linux it appears as a serial device such as `/dev/ttyUSB0`.

```sh
picocom -b 115200 --flow n /dev/ttyUSB0
```

### Turn XON/XOFF flow control off

XON/XOFF, also called software flow control, lets either end of a serial line ask the other to
stop sending for a moment. It does so with two ordinary bytes in the data itself: XOFF (0x13,
which is Ctrl-S) means "stop", and XON (0x11, Ctrl-Q) means "carry on".

When a terminal program has it turned on (`--flow x` in picocom, shown as
`flowcontrol : xon/xoff` when it starts), the PC acts on those two bytes whenever they arrive from
the PicoCalc:

- after a 0x13, the PC sends nothing that is typed until a 0x11 arrives;
- both bytes are removed from what the terminal program receives.

Pimix never sends these bytes to control the flow. At 115200 baud it has no need to: received
bytes are taken as they arrive. So the setting protects nothing, and it does harm as soon as
either byte turns up in a program's output, as it will in anything that is not plain text:

- `cat` of a program or other binary file can leave the keyboard dead, which looks exactly like
  Pimix having hung;
- a file transfer over the serial line (XMODEM, when Pimix has it) loses bytes and fails.

With `--flow n` the PC passes every byte through in both directions and neither can happen.

If a session started without it seems to have frozen, try Ctrl-Q before anything else.

### Ctrl-S and Ctrl-Q in Pimix

Separately from the PC's setting, Pimix treats Ctrl-S and Ctrl-Q typed at the terminal as other
Unix systems do: Ctrl-S holds a program's output so that it can be read, and Ctrl-Q lets it
continue. Nothing is lost while output is held. A program that wants both keys for itself, as a
full-screen editor does, turns this off for as long as it runs (`IXON` in `termios`).

## The screen and keyboard

The screen is four terminals, `/dev/tty0` to `/dev/tty3`, each with a shell of its own. Alt with
F1 to F4 puts one of them on the screen. The kernel's messages are shown on the first, and on
the serial port, which is a fifth terminal, `/dev/ttyS0`; `/etc/ttys` lists the terminals that
get a shell. A message starts on a line of its own, below whatever a program left unfinished,
such as a prompt; the shell still has what was typed after it.

| Key | What it does |
| --- | --- |
| Alt+F1 to Alt+F4 | Shows the first to the fourth terminal |
| Ctrl-C, or Shift+Esc (Brk) | Ends what is in the foreground |
| Shift+Up, Shift+Down | Page up, page down |
| Shift+Tab, Shift+Del | Home, End |
| Shift+Left, Shift+Right | In the editor, back or forward a word |
| Ctrl+Up, Ctrl+Down | Scrolls the screen back a line, or forward again |
| Ctrl+Shift+Up, Ctrl+Shift+Down | Scrolls it a page |
| Esc | Goes back to the bottom of a screen that is scrolled back |
| Ctrl+Alt+Del | Restarts the system, after telling every program to end |
| The power key | Switches the PicoCalc off, after telling every program to end |

A key held down repeats when the keyboard's controller sends it again, as every release of its
firmware does from about a third of a second on, about eight times a second. `TERM` is `linux` on the screen and `vt100` on the serial port.

The terminals take the escape sequences that programs written for a VT100, xterm or the Linux
console commonly send: moving the cursor, erasing, inserting and deleting lines and characters,
a part of the screen that scrolls, sixteen colours (256-colour and RGB sequences become the
nearest of the sixteen), white on black unless a program asks for others, bold as the brighter
shade of a colour, or as cyan where no colour is asked for, underline, reverse, the VT100's
line-drawing characters, and UTF-8 for the line-drawing characters the font has. There is no
second screen for full-screen programs to change to; asking for one clears the screen.
[Text colours](#text-colours) says how to have others than white and cyan.

### Scrolling back

Each of the four terminals keeps the last 1024 lines that have left the top of its screen.
Ctrl+Up scrolls back to them, whatever program is running. Once scrolled back, the keys that
move through a file in `more` do so here without Ctrl: Up and Down go a line, Shift+Up and
Shift+Down a page, Home to the oldest line and End to the bottom. Esc goes to the bottom too,
and is not passed on to the program; any other key goes there and is typed.

What programs write in the meantime does not move the lines being read, and there is no cursor
until the screen is at the bottom again. A full-screen program that draws over what it drew
before leaves nothing to scroll back to, and neither do lines that `clear` or Ctrl-L wipes off
the screen. `printf '\033[3J'` clears the screen and drops what was kept. The lines take 128 KB
of PSRAM for each terminal that has scrolled; on a Pico 2 W that is the mainboard's, and lines are
kept only while `/dev/ram0` is mounted, as it is from the start. A terminal program at the serial port keeps lines
of its own.

The keys are with Ctrl and not Alt because clockworkpi's keyboard firmware turns on Caps Lock or
Num Lock when Alt and Shift are pressed together.

### Fonts

The screen starts with the HP 6x8 font that [PicoCalc Lua](https://github.com/sg/picocalc_lua)
ships, 6 pixels by 8, which gives 53 columns and 40 rows. `setfont` changes it for all four
terminals, and clears them and what they kept to scroll back to:

| Command | Glyph | Columns by rows |
| --- | --- | --- |
| `setfont -d` | 6 by 8, the font the system starts with | 53 by 40 |
| `setfont 6x10` | 6 by 10 | 53 by 32 |
| `setfont ProggyClean` | 7 by 13 | 45 by 24 |
| `setfont Acer8x8`, `setfont HP8x8` | 8 by 8 | 40 by 40 |
| `setfont Haxor12` | 8 by 14 | 40 by 22 |

The fonts are in `/lib/fonts`, in the format PicoCalc Lua loads, so any font made for it can be
put in `/usr/share/fonts`, where `setfont` looks first, or given to it by its path, as long as
its glyphs are 5 to 8 pixels wide and 8 to 16 high. [monobit](https://github.com/robhagemans/monobit) makes one from most
bitmap font formats: `monobit-convert font.bdf to --format=grasp font.fnt`. A program that is
running is told of the new size (`SIGWINCH`). The line-drawing characters are drawn as lines
only in the font the system starts with; in the others they are `+`, `-` and `|`.

### Text colours

Text is bright white, and bold text bright cyan, until `setcolor` changes them for all four
terminals:

| Command | What it does |
| --- | --- |
| `setcolor` | prints the two colours |
| `setcolor green` | changes the text's |
| `setcolor -b yellow` | changes that of bold text |
| `setcolor -b bright-green green` | changes both |
| `setcolor -d` | goes back to the ones the system starts with |

A colour is `red`, `green`, `yellow`, `blue`, `magenta`, `cyan` or `white` (a light grey), or
the brighter shade of one, such as `bright-white`. Text that a program gives a colour, such as the
prompt, keeps it. The change lasts until the system is started again; in `~/.profile`, the command
is run at each login.

### Backlights and battery

| File | Reading it | Writing it |
| --- | --- | --- |
| `/dev/backlight` | the screen's brightness, 0 to 255 | sets it: `echo 80 > /dev/backlight` |
| `/dev/kbdlight` | the keyboard's brightness, 0 to 255 | sets it |
| `/dev/battery` | the charge in percent and `charging` or `discharging` | |

The keyboard's controller rounds what is written, and reading gives the rounded value. Firmware
1.6 keeps the screen's light between 16 and 240 in steps of 16, so it never goes fully dark, and
the keyboard's in steps of 32 up to 224, with anything under 32 turning it off. jcs's rewrite of
the firmware has ten steps for the screen (0, 28, 56 and so on to 255, the lowest still lit) and
four for the keyboard (0, 85, 170 and 255); Pimix takes a level to the nearest step and reads the
step back as its level.

The controller switches the power off for `poweroff` and the power key with clockworkpi's
firmware 1.4 and later, six seconds after "Power off.", and with jcs's a second after. With 1.2
and older the system stops with the power on. The kernel's first lines name the firmware:
`firmware 1.6`, `firmware 1.4 or older` (only 1.6 and later give their version), or
`jcs's firmware 0.9`.

`backlight 80` and `backlight -k 80` set the two, and print them when given no number.
`battery` prints the charge and the voltage that reaches the processor's board.

At 10% the kernel logs a warning, and at 3% it has the system shut down as the power key does.
Neither happens until the battery has been seen charging or above 10%, so that a PicoCalc run
from USB with no cells in it stays on.

## Stopping the machine

| Command | What it does |
| --- | --- |
| `poweroff`, or the power key | Switches the PicoCalc off |
| `reboot`, or Ctrl+Alt+Del | Starts the system again |
| `reboot -b` | Starts the board as the USB drive that a new UF2 is copied to (BOOTSEL) |
| `halt` | Stops the system and leaves the power on |

Each asks `init`, which tells every program to end, waits up to three seconds for them, and
then stops the machine. With `-f` the machine stops at once and no program is told. Switching
off is done by the keyboard controller, whose firmware has been able to since its version 1.4
(Pimix prints the version at start); with an older one `poweroff` stops the system and leaves
the power on.

## The SD card

The card is `/dev/sd0` and the four partitions its partition table can hold are `/dev/sd0p1`
to `/dev/sd0p4`; a card with a GUID partition table, or partitions inside an extended one, is
seen as a card with none. The kernel says what it finds when it starts and whenever a card is
put in or taken out:

    sd0: SDHC card, 30436 MB
    sd0p1: 30000 MB, FAT32
    sd0p2: 435 MB, Linux

Pimix keeps its files in an **ext2** file system, which is what Linux's `mke2fs -t ext2`
makes: ext3 and ext4 as Linux makes them now have features it does not read, and it says so.
It also reads and writes **FAT16 and FAT32** with long file names (`vfat` to `mount`), which
is what the PicoCalc's boot loader and a PC want the first partition to be. FAT has no owners,
permissions, links or device files, so it is for carrying files to and from other machines
and not for the system's own. When the system starts, `/etc/rc` mounts what `/etc/fstab`
lists:

| What | Where | Unless |
| --- | --- | --- |
| the second partition | `/mnt/sd` | there is no card, or no such partition |
| its `home`, `root`, `usr`, `var` and `etc` directories | `/home`, `/root`, `/usr`, `/var` and `/etc` | the card has no such directory |
| the first partition | `/mnt/fat` | there is no card |

So a card with a `home` directory makes `/home` last, and one without is still there at
`/mnt/sd`. The same goes for `root`, which is root's home directory and keeps the shell's
history; make it with `mkdir -m 700 /mnt/sd/root`, so that only root can read it. The
firmware has nothing in `/usr` of its own: programs put in the card's `usr/bin` are found like
those in `/bin`. A card's `etc` takes the place of the firmware's `/etc` in a way
of its own: see [A card's own `/etc`](#a-cards-own-etc).

| Command | What it does |
| --- | --- |
| `mount` | lists what is mounted |
| `mount /dev/sd0p2 /mnt/sd` | mounts a file system; `-r` or `-o ro` so that it cannot be written, `-t ext2` to say what kind it is |
| `mount -o bind /mnt/sd/src /src` | makes a directory appear in a second place |
| `mount -o remount,ro /mnt/sd` | changes one that is mounted |
| `mount -a`, `mount /mnt/sd` | everything in `/etc/fstab`, or the one line of it for that place |
| `umount /mnt/sd`, `umount -a` | takes one off, or all of them; "busy" means a program is still in it, or a directory of it is mounted somewhere else |
| `df`, `df -h` | how full each file system is |
| `sync` | writes what is waiting to the card |
| `fdisk -l`, `fdisk /dev/sd0` | shows the partition table, or changes it: `m` lists the commands, and nothing is written before `w` |
| `mkfs.ext2 /dev/sd0p2` | makes an empty ext2 file system; `-L` gives it a label |
| `mkfs.fat /dev/sd0p1` | makes an empty FAT32 file system, or FAT16 on a small partition; `-n` gives it a label |
| `fsck.ext2 /dev/sd0p2` | checks an ext2 file system and asks before each repair; `-y` repairs without asking, `-n` only looks, `-f` checks one that says it is clean |

### A card's own `/etc`

Unless the card has an `etc` directory, `/etc` is the firmware's: it is in memory, and what is
changed in it is gone at power-off. To have it last, copy it to the card once:

```sh
cp -r /etc /mnt/sd/etc
```

From the next start on, the card's `etc` directory is mounted on `/etc` before anything else is
read from there, `/etc/fstab` included. Nothing is copied either way: `/etc` *is* the card's
directory, so `/etc/hostname` and `/mnt/sd/etc/hostname` are the same file, and a change to
either is on the card at once. The firmware's own `/etc` is still in memory, out of sight under
the card's.

- `/etc/rc` is the one exception: the system starts it before the card is mounted, so the
  firmware's copy always runs and the card's is never read.
- A newer firmware's `/etc` does not reach the card's copy, and a file that the card's copy
  does not have is not in `/etc` at all. To see or take a file from the firmware's `/etc`, put
  the card's aside for a moment:

  ```sh
  umount /etc                       # the firmware's /etc is in sight
  cp /etc/rc.network /mnt/sd/etc/   # one file at a time, so the card keeps its passwords
  mount /etc                        # the card's again
  ```

### Taking the card out, and losing power

What is written goes to the card within five seconds, and at once with `sync`. **Take the
card out only after `umount`, or after `halt`, `reboot` or the power key have stopped the
machine**: those leave the file systems marked as clean.

An ext2 file system that was not unmounted is checked and put right when the system next
starts, by `fsck.ext2 -p` in `/etc/rc`, which says what it repaired. Files that were being
written when the power went may be short or gone, and any that lost their names are put in
`lost+found`; what was not being written is as it was. The check reads every inode, which is
quick on a file system made by `mkfs.ext2` (at most 32 MB of them, whatever the card's size)
and can take minutes on a large one made by a PC's `mke2fs` with its usual settings.
`fsck.ext2` has the memory for a file system of about 40 GB; one that it cannot check or
cannot put right is mounted so that it can be read and not written, for `e2fsck` on a PC to
deal with. A fault found in a file system while it is in use makes it read-only and says so.

There is no check for FAT on the device. A FAT partition that was not unmounted is used all
the same, with a message at each start until `fsck.fat` or Windows has looked at it.

### Making a card

On the PicoCalc itself, with a card that has nothing on it that is wanted (a device cannot be
changed while one of its partitions is mounted, so the card's are unmounted first):

    cd /
    umount -a
    fdisk /dev/sd0          o (a new table), n (a partition; +SIZE for its end), t and c
                            (FAT32's type for the first), n (the second, of the rest), w
    mkfs.fat /dev/sd0p1
    mkfs.ext2 /dev/sd0p2
    mount -a
    mkdir /mnt/sd/home /mnt/sd/usr /mnt/sd/var
    mkdir -m 700 /mnt/sd/root
    mount -a

On a PC, give the card a partition table (`fdisk`, `gparted`) with a FAT32 partition first
and a Linux partition second, and then, with the card's own device in place of `sdX`:

    sudo mke2fs -t ext2 /dev/sdX2

The PicoCalc's boot loader wants its own files in the FAT partition; neither way of making a
card puts them there.

`./build.sh card` makes `build/card.img` with both partitions and the C compiler and the manual
pages in `usr`, to be given to `picocalc-sim --card` or written to a card of 128 MB or more;
`tools/mkcard` makes one of another size or with a directory's files in it. For a card made
another way, copy the files under `build/card` into its ext2 partition.

### Sending and receiving files over the serial port

`rx` receives a file and `sx` sends one with XMODEM, over the terminal they are run from, so
from the shell on the serial port. With picocom, which runs lrzsz's programs for the PC's side
(`apt install lrzsz`):

    picocom -b 115200 --flow n --send-cmd "sx -vv" --receive-cmd "rx -vv" /dev/ttyUSB0

| To | On Pimix | Then in picocom |
| --- | --- | --- |
| send a file to Pimix | `rx -t hello.c` | Ctrl-A Ctrl-S and the file's name on the PC |
| fetch a file from Pimix | `sx hello.c` | Ctrl-A Ctrl-R and a name for it on the PC |

XMODEM does not say how long a file is: the receiver gets it filled up to a whole number of
blocks of 128 bytes with the character 0x1a. `rx -t` takes those off again and is the one to
use for text; without `-t` the file is kept as it came, which is right for a program (the extra
bytes after its end do no harm) and for anything else that must not lose a 0x1a of its own.
`sx -k` sends blocks of 1024 bytes, which is quicker.

## The hardware as files

Everything below is read and written with the ordinary commands, so a shell script can use it.
`ls /dev` lists what there is.

### The pins of the header

Six of the processor's pins are on the PicoCalc's right-hand header: 2, 3, 4, 5, 21 and 28.
Each can be put to one use at a time, and `cat /proc/pins` shows which has which. A use that
finds its pin taken fails with "Device or resource busy".

| Use | Files | Pins |
| --- | --- | --- |
| an input or an output | `/dev/gpio/N` | any |
| a square wave | `/dev/pwm/N` | any, but see below |
| I2C | `/dev/i2c0` | 4 (SDA) and 5 (SCL), while a program has it open |
| a serial port | `/dev/ttyS1` | 4 (transmit) and 5 (receive), while a program has it open |
| the mainboard's PSRAM | `/dev/ram0` | 2, 3 and 21, while it is open or mounted; on a Pico 2 W it is mounted from the start |
| a voltage | `/dev/adc/2` | 28, which can be anything else at the same time |

**Inputs and outputs.** Reading `/dev/gpio/N` gives `0` or `1`. Writing `in`, `up` or `down`
makes the pin an input, plain or with a pull up or down; `out`, `0` or `1` makes it an output.
The `gpio` command does the same and is shorter:

```sh
gpio                    # every pin: how it is set and its level
gpio 4 1                # pin 4 an output, high
gpio 28 up; gpio 28     # pin 28 an input pulled up, then its level
gpio 28 wait fall 10    # waits up to 10 seconds for it to go low; exit status 1 if it does not
gpio 4 in               # gives pin 4 up
```

A pin stays as it was set after the command has ended, and stays taken until it is `in` again.
This blinks pin 4 until pin 28 is joined to ground:

```sh
gpio 28 up
while [ $(gpio 28) = 1 ]; do gpio 4 1; sleep 0.2; gpio 4 0; sleep 0.2; done
gpio 4 in; gpio 28 in
```

On the first RP2350s (revision A2, which Pimix prints at start, and which some Pico Plus 2 W
boards have) a pin set to `down` can be read only by switching its input on for the moment of
the read, so `gpio PIN wait` looks at such a pin 100 times a second instead of being told of
each edge. An edge is noticed up to a hundredth of a second late, and **a pulse shorter than
that can be missed altogether**. For fast signals on those chips use `up`, or `in` with a
pull-down resistor on the board. Pins set to `up` or `in` are not affected. A pin that no
driver holds has its input switched off, so that on those chips it rests low and not near 2 V.

**Square waves.** `echo 1000 25 > /dev/pwm/4` puts 1000 Hz on pin 4, high for 25% of each wave
(50% if no second number is given); `echo off > /dev/pwm/4` stops it. From 10 Hz to 1 MHz. Pins
2 and 3 share a counter and so must have the same frequency, as must 4 and 5; pin 21 is the
same output as pin 5, so only one of those two can be a wave at a time.

**I2C.** `i2c scan` lists the addresses at which something answers, `i2c get 0x48 0 2` reads
two bytes from register 0 of the device at 0x48, `i2c write 0x48 1 0x60` writes bytes to it and
`i2c read 0x48 4` reads without writing first. `-s 400000` sets the speed, which is 100000 bits
a second otherwise. Programs use `ioctl` on `/dev/i2c0`; see `include/pimix/abi.h`.

**The second serial port.** `/dev/ttyS1` is 115200 baud, 8 data bits, no parity until told
otherwise, and passes bytes as they are, with no echo and no editing of lines:

```sh
stty 9600 < /dev/ttyS1          # the speed is kept until the next restart
cat /dev/ttyS1 &                # what arrives
echo hello > /dev/ttyS1         # what is sent
```

`stty 9600` with no file changes the speed of the terminal it is typed at, the USB-C port
included, so the terminal program on the PC must change with it.

### Voltages, the button and the processor's temperature

| File | What reading it gives |
| --- | --- |
| `/dev/adc/2` | the voltage on pin 28 of the header, in millivolts, 0 to 3300 |
| `/dev/adc/vsys` | the voltage that reaches the processor's board, in millivolts |
| `/dev/adc/temp` | the processor's temperature in degrees Celsius, such as `31.4` |
| `/dev/button` | `1` while the button marked BOOT on the processor's board is held down |

### Sound

`beep` plays a tone, 440 Hz for a fifth of a second unless told otherwise: `beep -f 880 -l 500`.
`play` plays WAV files that are not compressed, or samples alone when told their rate:

```sh
play tune.wav
play -r 22050 -b 16 -c 2 samples.raw
```

What is written to `/dev/audio` is played as 8000 samples a second, 8 bits each without a sign,
until a program asks otherwise with `ioctl`: 4000 to 48000 a second, 8 or 16 bits, one channel
or two. One program has it at a time. The first sound after the system starts begins a fifth
of a second late, while the output is brought up slowly so as not to thump.

### The screen's pixels and the keys

`/dev/fb0` is the screen as 320 rows of 320 pixels, two bytes each, the low byte first: 5 bits
of red, 6 of green and 5 of blue. While a program has it open the screen is that program's, and
the terminals draw nothing; when the last closes it they are drawn again with whatever was
written to them meanwhile. `dd if=picture.raw of=/dev/fb0` shows a picture for as long as `dd`
runs, so a script keeps it open: `(cat picture.raw; sleep 5) > /dev/fb0`.

`/dev/kbd` gives two bytes for everything a key does: 1 for pressed, 2 for held or 3 for let
go, then the key. While a program has it open the keys type nothing at the terminals. The power
key, Ctrl+Alt+Del and Alt with F1 to F4 work as always. The codes of the keys are in
`include/pimix/abi.h`.

### The clock, random numbers and the watchdog

The time is set with `date` (`date 122114302026` is 14:30 on 21 December 2026) and is kept
through a restart, but not through the power being off: the PicoCalc has no clock battery, and
a system that has been off starts at the beginning of 2026. `/dev/rtc` is the same clock as a
number of seconds since 1970, to read or to write.

`/dev/random` and `/dev/urandom` are the same: bytes from the processor's hardware source of
random numbers.

`/dev/watchdog` restarts the PicoCalc unless it is written to at least every 8 seconds, from
the first write on. Writing `V` and closing it stops it again; closing it any other way leaves
it running, so that a program that dies is noticed.

### The mainboard's PSRAM

`/dev/ram0` is the 8 MB of PSRAM soldered to the PicoCalc's mainboard, as a disk. It keeps what
is on it through a restart, and loses it when the power goes off.

```sh
mkfs.ext2 /dev/ram0             # once after each power-on
mount /dev/ram0 /mnt/ram
```

It has pins 2, 3 and 21 of the header while it is open or mounted, and gives them back when it
is not. A line in `/etc/fstab` that mounts it at start is there with a `#` in front; taking the
`#` away lasts only if the card has an `/etc` of its own (see
[A card's own `/etc`](#a-cards-own-etc)).

On a Pico 2 W the chip is in use from the start, since the board has little memory of its own.
`/etc/rc` makes an empty file system of about 7 MB there each time the system starts and mounts it as
`/tmp`, and the kernel keeps the last 712 KB, which `/dev/ram0` does not show, for the lines that the
terminals scroll back to and for what `/dev/fb0` shows. So pins 2, 3 and 21 are taken. To have them,
`umount /tmp`, or for good put a `#` in front of the line for `/dev/ram0` in the card's own
`/etc/fstab`: `/tmp` is then in the memory that programs share, and there is no scrolling back. The same
happens if the chip does not answer. `/dev/fb0` takes the chip by itself while it is open.
On either board a line in `/etc/fstab` that mounts `/dev/ram0` at `/tmp` has this done to it.

## The network

The radio on the processor's board joins a WiFi network on the 2.4 GHz band. Addresses are
IPv4, and come from the network's DHCP server unless they are given by hand.

### Joining a network

| Command | What it does |
| --- | --- |
| `wifi scan` | lists the networks in range, the strongest first |
| `wifi join NAME` | joins, asking for the key without showing it; `wifi join NAME KEY` has it on the line instead |
| `wifi` | says whether a network is joined, and how strong its signal is |
| `wifi leave` | leaves the network, which stays remembered |
| `wifi up` | joins the remembered network |
| `wifi forget` | leaves and forgets |
| `ifconfig` | shows the addresses: the machine's own, the gateway's and the DNS server's |
| `ifconfig wlan0 ADDRESS [MASK [GATEWAY [DNS]]]` | sets them by hand; `ifconfig wlan0 dhcp` asks the network again |

`wifi join` takes the network to be WPA2 unless `-s` says `wpa`, `wpa3`, `wpa2+wpa` or
`wpa3+wpa2`; a key of nothing is for a network without one. `-t SECONDS` changes how long it
tries (30), and `-n` joins without remembering.

A joined network is remembered in `/etc/wifi.conf`, **with its key as it was typed**, in a file
only root can read. When the system starts and that file is there, `/etc/rc` runs
`/etc/rc.network` in the background, which joins the network and then sets the clock with
`ntpdate`.

The kernel says on the console when it starts to join a network, and how that went, whether
at startup or for `wifi join` and `wifi up`:

```
wlan0: joining "Home"
wlan0: joined "Home", address 192.168.1.50 from DHCP
```

or `wlan0: "Home" was not joined:` and the reason. At startup the join goes on while the system
does, so these lines often come just after the first prompt; `dmesg` shows them again. Like the rest of `/etc`, the file is in memory and gone at power-off unless the card
has an `etc` directory of its own (`cp -r /etc /mnt/sd/etc`, once; see
[A card's own `/etc`](#a-cards-own-etc)).

### Programs

| Command | What it does |
| --- | --- |
| `ping HOST` | sends echo requests until Ctrl-C; `-c COUNT`, `-i SECONDS` between them, `-s BYTES` in each, `-W SECONDS` to wait for an answer |
| `host NAME...` | the address a name has |
| `nc HOST PORT` | connects, sends what it reads and prints what arrives; `nc -l PORT` waits for one connection instead; `-u` for UDP |
| `netstat` | the TCP connections and UDP sockets that have somewhere to send to; `-l` lists the ports that are waited on instead, `-a` both, `-t` or `-u` only TCP or UDP, `-e` whose each is |
| `telnet HOST [PORT]` | a terminal on another machine; Ctrl-] ends it |
| `wget http://HOST/PATH` | fetches a file into the current directory; `-O FILE` says where, `-O -` prints it, `-q` says nothing |
| `ftp HOST [PORT]` | fetches and sends files; `help` lists its commands, which it also reads from a script on its standard input |
| `ntpdate [SERVER]` | sets the clock from a time server (pool.ntp.org); `-q` only prints the time |

`wget` does not do `https`. The names of the usual services (`http`, `ftp`, `telnet` and so on)
can be given for ports.

`netstat -l` is how to see which servers are running: `0.0.0.0:23` with `LISTEN` is `telnetd`.
The UDP socket on port 68 that is always there is the kernel's own, for DHCP. `netstat` gives
addresses and ports as numbers only, and leaves the Recv-Q and Send-Q columns out when they
would not fit across the terminal, as they do not on the screen with the standard font.
`/proc/net/tcp` and `/proc/net/udp`, which it reads, have the layout Linux gives them, with
nothing for the timers or the inode.

### Servers

None is started unless asked for.

| Command | What it serves |
| --- | --- |
| `telnetd &` | a terminal that asks for a name and password, to up to four `telnet` connections at a time (port 23) |
| `ftpd &` | a user's files, once the user's name and password have been given, to FTP clients in passive mode, which is what they use unless told otherwise (port 21) |
| `httpd [-p PORT] [DIRECTORY] &` | the files of a directory, `/var/www` if none is given, to web browsers (port 80); a directory without an `index.html` is listed |

To have them start with the system, take the `#` from their lines in `/etc/rc.network`.

**Telnet and FTP send everything as it is typed, passwords included**, so anyone who can listen
on the network can read them: they are for a network of your own. An account that has no
password, as root has until `passwd` gives it one, cannot be entered through either. `ftpd`
does what the user who logged in could do at a terminal and no more. `httpd` reads files as
the user `nobody`, so it serves only what everyone may read; it asks nobody for a password.

A shell that came in by `telnetd` has a terminal of its own, `/dev/pts/0` to `/dev/pts/3`, with
the size of the window the client reported, and job control works in it. If the connection
drops, the shell and what it was running are ended.

### The clock

The PicoCalc has no clock that runs with the power off. `halt`, `reboot` and the power key save
the time in `/var/lib/clock`, and at the next start a clock that is behind that time is put
forward to it, so that the time never goes backwards past files already written; `ntpdate`
then puts it right when there is a network. `/var` is on the card only if the card has a `var`
directory (`mkdir /mnt/sd/var`, once; a card made by `tools/mkcard` has one).

### The light

`/dev/led` is the light on the processor's board, which is wired to the radio: `echo 1 >
/dev/led` turns it on, `echo 0` off, and reading it gives what was last written.

## Users

Every process belongs to a user, and every file and device has an owner, a group and a mode
that say who may read, write and run it. Root (user 0) may do anything; the system starts with
root as its only user, **without a password**.

| Command | What it does |
| --- | --- |
| `adduser NAME [GROUP...]` | makes an account with a home in `/home/NAME`, and asks for its password; the groups are extra ones to put the user in |
| `passwd` | changes your password; as root, `passwd NAME` changes anyone's, `passwd -l NAME` locks an account and `passwd -d NAME` takes its password away |
| `su NAME`, `su - NAME` | a shell as another user, after that user's password; root if no name is given; with `-`, as if NAME had logged in |
| `login NAME` | as root: starts a session for NAME on this terminal |
| `id`, `whoami` | who you are, and the groups you are in |
| `chown`, `chgrp`, `chmod` | change a file's owner (root only), its group and its mode |
| `ps` | shows whose each process is |

What an account without a password means: it can be entered at a login prompt on one of the
machine's own terminals without being asked anything, and **not** through `su`, `telnetd` or
`ftpd`. So root with no password is open to whoever holds the PicoCalc and to nobody on the
network.

The terminals start as they always have, with root's shell and no questions. To have one ask
for a name and password, put the word `login` after its line in `/etc/ttys`:

```
tty0   linux   login
```

The word `wait` there has the shell started only once someone is at the terminal: when it is first
shown on the screen, or when Enter is pressed on the serial port. It then takes no memory until it
is used, nor after its shell has ended.

The accounts are in `/etc/passwd` and `/etc/group`, and what is kept of each password in
`/etc/shadow`, which only root can read. All of `/etc` is in memory and starts afresh at every
power-on unless the card has an `etc` directory (`cp -r /etc /mnt/sd/etc`, once; see
[A card's own `/etc`](#a-cards-own-etc)), and `/home` likewise needs a `home` directory on the card.
There is no command that removes an account: delete its lines from the three files and remove
its home.

What only root may do: mount and unmount, set the clock and the host's name, stop or restart
the machine, make device files, listen on ports below 1024, join or leave a WiFi network and
set addresses, signal other users' processes, give a file to another owner.

The group `hw` is for the hardware someone could spy or play tricks with: the keys as they are
pressed (`/dev/kbd`), the screen's pixels, sound, the header's pins, I2C and the lights.
`adduser NAME hw` puts a user in it. Disks (`/dev/sd0` and the rest) are root's alone, since
reading one reads every file on it whatever its mode.

A file on a FAT file system has no owner or mode of its own: all of it is root's, readable by
everyone and writable by root.

A password is kept as `$pbkdf2-sha256$ROUNDS$SALT$HASH`: PBKDF2 with HMAC-SHA-256, 2000 rounds.
That is far fewer rounds than a desktop system uses, because of how slow the processor is, so
someone who got hold of `/etc/shadow` (which takes root, or the SD card in a reader) could try
guesses quickly. Use a long password where that matters.

## Compiling on the PicoCalc

With the card that `./build.sh card` makes, C programs are compiled on the PicoCalc itself:

```sh
cc -o hello hello.c        # compiles and links
./hello
cc -c one.c two.c          # one.o and two.o
ar rcs libmine.a one.o two.o
cc -O1 -o prog main.c -L. -lmine
```

`make` is sbase's. Its rules for `.c` files call `$(CC)`, which POSIX says is `c99`; Pimix has
no `c99`, so a makefile says `CC = cc`.

`cc` takes `-c`, `-E`, `-o`, `-I`, `-D`, `-U`, `-O`, `-g`, `-w`, `-L`, `-l`, `-Wl,OPTION`, `-v`
(which shows the commands it runs) and the compiler's own `-f`, `-m` and `-W` options. It runs
the compiler in `/usr/lib/tcc` on each source file and then `ld`, which links the objects with
the C library. `ld --memory BYTES` (`cc -Wl,--memory,BYTES`) sets how much memory the program
asks for beyond its data, for its heap and stack, as `chmem` does on the build machine.

The compiler is a fork of TinyCC for the Cortex-M33 (matgla/tinycc), run in its mode for
ordinary C; it has its own optimiser (`-O1`). It is far smaller and quicker than GCC, and its
code is larger: sbase's `cat` comes to 17.7 KB from it and 14.5 KB from GCC. It is held to one
commit of the fork, with Pimix's two small changes in `third_party/patches/tinycc.patch`.

What differs from programs built with `tools/pimix-cc`:

- A program compiled on the device keeps its constants, string constants among them, in its
  own memory beside its data, where GCC's are in the program file and shared by everyone
  running it. It works the same; it takes more memory.
- Programs and object files from either compiler can be linked together, as the libraries
  built by GCC are with everything compiled on the device.
- `ld` and `ar` are Pimix's own, and also run on the build machine: `PIMIX_LD`, set to an `ld`
  built there (`cc -std=c11 -D_XOPEN_SOURCE=700 -o ld user/bin/ld.c`), has `tools/pimix-cc`
  link with it in place of the GNU linker. Everything in the image has been linked that way
  and passed the tests.

## Manual pages

`man ls` shows the manual page for `ls`. The pages are on the SD card, under `/usr/share/man`:
sbase's own for its utilities, and Pimix's for everything else, in section 8 for the programs
that set the system up and in section 1 for the rest.

| Command | What it does |
| --- | --- |
| `man ls`, `man 8 mount` | Shows a page, or the one in section 8 |
| `man -k network` | Lists the pages that have a word in their names or one-line descriptions |
| `man -w ls` | Says which file a page is in |
| `man -l FILE` | Shows a page that is not among the others, such as one being written |
| `more FILE` | Shows a file a screenful at a time |

A page is formatted to the width of the screen, and goes through `more`: Space for the next
screenful, Enter for the next line, `b` to go back, `/` and some text to search for it, and `q`
to quit (`man more` has the rest). The size of a terminal program's window on the serial port is
not known to Pimix, so pages there are 78 columns wide and `more` takes the screen to be 24
rows, unless `stty rows 40 cols 100` (with the window's own numbers) says otherwise.

Pimix's own pages are in `user/man`; `./build.sh card` lays them out in `build/card` with
sbase's, and for a card made another way, copy `build/card/usr/share/man` to the card's
`usr/share/man`. They are written in mdoc, the language of BSD's manual pages, but `man` also
formats pages in man, the older language that most other programs' pages are written in, so a
page copied from another system shows as it should, as long as it is not compressed. It formats
what pages for programs use, not the whole of roff: of roff itself, strings, number registers,
macros a page defines, conditions, `.so` and tables written for tbl.

## The editor

`kilo FILE` edits a file. It is Salvatore Sanfilippo's kilo as PicoCalc Lua extended it, here
using the terminal and files as any Unix program does, so it works on the screen and on the
serial port alike.

| Key | What it does |
| --- | --- |
| F1 or Ctrl-S | Saves |
| F2 or Ctrl-Q | Leaves; asked three times if there are changes that are not saved |
| F3 or Ctrl-F | Finds text as it is typed, with case mattering; Down or Right goes to the next match and Up or Left to the one before, Enter stays there, Esc goes back to where the search began |
| F4 | Starts and ends marking; with text marked, Ctrl-C copies, Ctrl-X cuts, Tab indents |
| Ctrl-V | Pastes |
| Ctrl-L | Shows or hides line numbers |
| Ctrl+Tab | Takes a tab from the start of the line |

C and Lua files are coloured. A file is written beside the old one and then takes its place, so
a save that fails leaves the old file whole. The editor holds the whole file in memory and has
1 MB for it, which is enough for a file of about 600 KB (40 KB on a Pico 2 W).

## The shell

`sh` is Pimix's own. It is a POSIX shell in most of what scripts use: pipelines, redirections,
here-documents, variables and their `${...}` forms, `$(...)`, `$((...))`, `if`, `while`, `until`,
`for`, `case`, functions, `&` and `wait`, `set -e -u -x -f`. Where it differs:

- In a script, the last command of a pipeline runs in the shell itself, so `echo a b | read x y`
  sets `x` and `y`. At the prompt it does not: there every command of a pipeline is a process of
  its own, so that Ctrl-Z can stop the whole of it.
- `echo` prints backslashes as they are; use `printf` for `\n` and the like.
- `local`, `$((i++))` and prompts that expand variables (`PS1='$PWD # '`) are there although
  POSIX does not ask for them.
- Aliases are used in scripts as well as at the prompt, as POSIX says and dash does (bash uses
  them only at the prompt).
- Not there yet: `getopts`, `fc`, `hash`, `times`, `ulimit`, the `set` options other than
  `-e -f -u -x` and `-o emacs`, and `!` to repeat a line from the history.

It reads `/etc/profile` and `~/.profile` when started by `init`. `/etc/rc` is run once at start.

### Aliases

`alias ll='ls -l'` makes `ll` stand for `ls -l` wherever a command begins; `~/.profile` is the
place for those that should always be there.

| Command | What it does |
| --- | --- |
| `alias` | Lists the aliases, as commands that would define them again |
| `alias NAME=TEXT ...` | Defines each |
| `alias NAME ...` | Lists those |
| `unalias NAME ...`, `unalias -a` | Removes each, or all of them |
| `type NAME`, `command -v NAME` | Say what an alias stands for, among the rest |

An alias is used from the line after the one that defines it. Its text is not used again for
its own name, so `alias ls='ls -F'` works, but another alias at the start of its text is. If
the text ends with a space, the word after it is looked up as an alias too (`alias sudo='sudo '`).
Quoting any part of the word, as in `\ls`, runs the command without the alias.

### Colours

`PS1` is the prompt. The one that `/etc/profile` sets shows the current directory in green; to have
another, set it in `~/.profile`:

```sh
PS1='\e[1;33m\w \e[36m$\e[m '      # the directory in yellow, then a cyan $
```

`\e` (or `\033`) is the escape character that a colour's sequence begins with, and `\w` the current
directory, with `~` for the home directory. A number from 30 to 37 is black, red, green, yellow, blue,
magenta, cyan or white, 40 to 47 the same behind the text, `1;` before one of the first the brighter
shade, `4` underline, `7` reverse, and `\e[m` goes back to the colours of ordinary text. In scripts,
`printf` takes `\033` for the escape character.

`ls` and `grep` take `--color=auto`, which colours what goes to a terminal and nothing that goes to a
file or another program, `--color=always` and `--color=never`. `/etc/profile` has an alias that turns
it on for `ls`; `unalias ls` in `~/.profile` turns it off, and `alias grep='grep --color=auto'` there
turns it on for `grep`.

### Typing at the prompt

The line being typed can be changed before Enter is pressed, as in bash, and long lines go on
to the next row of the screen:

| Key | What it does |
| --- | --- |
| Left, Right | Moves the cursor a character (Ctrl-B, Ctrl-F) |
| Shift-Left, Shift-Right | Moves it a word (Ctrl- or Alt- with the arrow, Alt-B, Alt-F) |
| Home, End | Moves it to the start or the end of the line (Ctrl-A, Ctrl-E) |
| Backspace, Del | Deletes the character before the cursor, or the one under it (Ctrl-D, which on an empty line ends the shell) |
| Ctrl-W | Cuts back to the blank before the cursor |
| Alt-Backspace, Alt-D | Cuts the word before the cursor, or the one after it |
| Ctrl-U, Ctrl-K | Cuts everything before the cursor, or everything after it |
| Ctrl-Y | Puts back what was cut last |
| Up, Down | Goes back and forward through the lines typed before (Ctrl-P, Ctrl-N) |
| Ctrl-R | Searches them: type part of a line, Ctrl-R again for an older one, Enter to run the line found, any other key to change it first, Ctrl-G or Esc to give up |
| Tab | Completes the word before the cursor, as far as what it could be agrees; a second Tab lists what it could be |
| Ctrl-L | Clears the screen |
| Ctrl-C | Gives up the line and starts a new one |

Tab completes the first word of a command from the shell's own commands, its functions, the
aliases and the programs on the `PATH`; a word that begins with `$` from the variables, one that begins
with `~` from the users, and any other word from the names of files. A directory's name gets a
`/` after it, and a name with spaces or other special characters gets the backslashes or the
closing quote it needs.

Each line is kept in the history as Enter is pressed, and added to the end of `~/.sh_history`
at once, so that a shell ended by the power going off loses none of it. A line that begins with
a space, or is the same as the one before, is not kept. `HISTSIZE` is how many lines are kept
(100 unless set), and `HISTFILE` the file (none if set to nothing). `/root` is in memory unless
the card has a `root` directory, so root's history lasts only if it does: see
[The SD card](#the-sd-card).

| Command | What it does |
| --- | --- |
| `history`, `history 10` | Lists the lines kept, or the last 10, oldest first |
| `history -c` | Forgets them, and removes the file |
| `set +o emacs`, `set -o emacs` | Turns the line editing off, or on again; `set -o` lists the options |

On the serial port the shell asks the terminal program how wide it is each time it prompts
(Ctrl-L after making the window wider is enough for a line being typed). A terminal program
that does not answer costs a quarter of a second at each of the first three prompts, and is
then not asked again; `TERM=dumb` turns the line editing off for one that cannot move the
cursor.

`stty` shows and changes a terminal's settings (`stty sane` puts right a terminal that a
program left in a state it should not have), and `clear` clears the screen.

### Stopping, continuing and ending programs

| Key or command | What it does |
| --- | --- |
| Ctrl-C | Ends what is in the foreground, or gives up the line being typed |
| Ctrl-\\ | The same, for a program that takes no notice of Ctrl-C |
| Ctrl-Z | Stops what is in the foreground and brings back the prompt |
| `command &` | Starts a command in the background |
| `jobs` | Lists what is stopped or in the background, each with a number |
| `fg %1`, `bg %1` | Continues job 1 in the foreground, or in the background |
| `kill %1`, `kill 23` | Asks job 1, or process 23, to end; `kill -9` does not ask |
| `wait %1` | Waits for job 1 and gives its exit status |
| `trap 'commands' INT` | Runs the commands when the shell itself gets a signal; `trap ... EXIT` when it ends |

A program in the background that tries to read from the terminal is stopped until `fg` puts it
in the foreground. One that only writes carries on.

Signals have the numbers they have on Linux, so `kill -9`, `kill -19` and the exit status of a
command ended by a signal (128 plus the number) are what they would be there. `kill -l` lists
the names.

### Looking at the system

| Command | What it shows |
| --- | --- |
| `file NAME ...` | what kind of file each is, going by what is in it: a Pimix program and the memory it asks for, firmware, a picture and its size, a sound, an archive, a script, text and so on; `file -s /dev/sd0p2` says what is on a partition |
| `ps` | every process: its number, its parent's, its state, its terminal, its memory and the time it has run |
| `free` | memory in KB: what programs share, and the kernel's own SRAM |
| `dmesg` | what the kernel has said since it started |
| `cat /proc/mounts`, `/proc/programs`, `/proc/uptime`, `/proc/version` | what `mount` lists; the programs read from the card that are held in memory; seconds since the start; the kernel's version |
| `cat /proc/pins`, `/proc/gpio` | which use has each of the processor's pins; how the header's pins are set |
| `cat /proc/net/tcp`, `/proc/net/udp` | the network's sockets, as `netstat` lists them |

A program run from the card is read into memory once however many processes run it, and is
kept there after the last has ended, until its file changes or the memory is wanted.

## Layout

| Directory | Contents |
|---|---|
| `kernel` | the kernel: `core`, `fs`, `block`, `tty`, `drivers`, `net` |
| `include/pimix` | what the kernel and programs share: system call numbers, structures |
| `lib` | the C library for programs |
| `user` | `init`, the shell, the editor, Pimix's own small programs (`bin`), how sbase's utilities and the compiler for the card are built (`sbase`, `cc`), the manual pages (`man`), and the files the system starts with |
| `tools` | tools for the build machine: `pimix-cc`, `mkbootfs`, `mkcard`, `chmem` |
| `tests` | tests for the build machine (`host`, `tools`, `sh`), the simulator (`sim`) and the firmware they run |
| `trials` | experiments that settled design questions |
| `third_party` | `fetch.sh`, which clones what Pimix builds from but does not contain |

## Licence

MIT; see [LICENSE](LICENSE). What comes from elsewhere keeps its own licence:

- sbase, which is fetched and not kept here: MIT/X Consortium.
- picolibc, likewise fetched: BSD.
- The C compiler on the card (matgla/tinycc, fetched): LGPL 2.1. Its library of helper
  functions (`libtcc1.a`) is linked into every program compiled on the device. Of its files,
  `libtcc1.c` allows that without conditions; the others carry no notice of their own and so
  come under the fork's LGPL 2.1, which asks that a program given to others with them in it
  can be linked again by whoever has it, for example by giving its object files too.
- `libgcc.a` on the card, which is GCC's and is copied from the build machine's
  arm-none-eabi-gcc: GPL 3 with the GCC Runtime Library Exception, under which programs linked
  with it are not bound by the GPL. The file itself is, and a card given to others should come
  with a way to get GCC's source (the Arm GNU Toolchain's sources, from Arm).
- lwIP, which is built into the kernel from the copy in the Pico SDK: BSD 3-clause.
- The radio's driver (cyw43-driver) and the radio's firmware, likewise from the Pico SDK and
  built into the kernel: under `LICENSE.RP` in the SDK's `lib/cyw43-driver`, which allows use
  and redistribution only with the RP2040 or another chip made by Raspberry Pi. None of it is
  kept here, but a built image contains it and carries that condition.
- `user/kilo`: BSD 2-clause, Salvatore Sanfilippo; see `user/kilo/LICENSE`. The changes are
  PicoCalc Lua's.
- `kernel/drivers/font.c`, the font the screen starts with, and `user/root/lib/fonts`:
  fonts that PicoCalc Lua ships in `sd_files/lua/fonts`, as it ships them. PicoCalc Lua is
  under the BSD 3-clause licence given in `font.c`; it does not record where the fonts
  themselves come from.
