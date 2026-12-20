# Pimix

A small Unix-like operating system for the [PicoCalc](https://www.clockworkpi.com/picocalc) fitted
with a Pimoroni Pico Plus 2 W (RP2350B, 16 MB flash, 8 MB PSRAM).

The design, the reasons for it, and the order of work are in [PLAN.md](PLAN.md).

## Status

Under construction. `build/pimix.uf2` boots to a shell on the serial port, with about ninety
utilities. What exists so far:

- A kernel core: preemptive scheduler, timers, memory allocators, fault reports.
- Processes that run C programs in place from flash, with system calls, memory protection and
  stack limits.
- A file layer: an in-memory root file system unpacked from an archive in the firmware image,
  `/dev`, pipes, symbolic links.
- A C library for programs (picolibc plus Pimix's own layer) and `tools/pimix-cc` to build them.
- A terminal layer on UART0.
- Signals, process groups and sessions: Ctrl-C ends the program in the foreground, Ctrl-\\ does
  so less politely, and Ctrl-Z stops it until `fg` or `bg` continues it.
- `init`, a shell with job control, and the utilities of
  [sbase](https://core.suckless.org/sbase/).

Not yet: the PicoCalc's own keyboard and screen, the SD card, the network, a compiler on the
device. What is in memory is lost at power-off, which until the SD card is supported is every
file that has been written.

## Building

Needed on the build machine:

- `arm-none-eabi-gcc` (13.2 is what has been used), `cmake`, `make`, `git`, `python3`
- the Pico SDK 2.3.1 in `../pico-sdk`, or wherever `PICO_SDK_PATH` says
- a native `gcc` for the tests that run on the build machine
- picocalc-sim in `../picocalc_sim/build/picocalc-sim`, or wherever `PICOCALC_SIM` says, for the
  tests that run in the simulator

```sh
third_party/fetch.sh    # once: clones picolibc and sbase at fixed versions
./build.sh              # builds build/pimix.uf2 and the test firmware
./build.sh test         # builds, then runs every test
./build.sh clean
```

A program of your own is built with `tools/pimix-cc`, which takes the options of `gcc`:

```sh
tools/pimix-cc -Os -o hello hello.c
```

To have it in the image, build it in `user/CMakeLists.txt` with `pimix_program()`, as `init` is
built there, and add it to the files given to `stage.sh`. Files other than programs go under
`user/root`.

## Running on the PicoCalc

Install a UF2 the way any PicoCalc firmware is installed: from the SD card with the uf2loader, or
by holding BOOTSEL while connecting the Pico Plus 2 W's own USB port and copying the file to the
drive that appears.

| File | What it is |
|---|---|
| `build/pimix.uf2` | the system: it boots to a shell on the serial port |
| `build/tests/system/system_test.uf2` | the same with test programs and scripts added, under `/bin` and `/test` |
| `build/tests/kernel/kernel_test.uf2` | scheduler, timers and allocators under load, reporting once a second |
| `build/tests/proc/proc_test.uf2` | programs, system calls, files and memory protection |
| `build/trials/pic/trial_pic.uf2` | position-independent programs run from flash and from PSRAM |
| `build/trials/bench/trial_bench.uf2` | memory and flash timing measurements |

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
- Not there yet: history and line editing beyond backspace and Ctrl-U, `getopts`, aliases.

It reads `/etc/profile` and `~/.profile` when started by `init`. `/etc/rc` is run once at start.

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

## Layout

| Directory | Contents |
|---|---|
| `kernel` | the kernel: `core`, `fs`, `tty`, `drivers` |
| `include/pimix` | what the kernel and programs share: system call numbers, structures |
| `lib` | the C library for programs |
| `user` | `init`, the shell, how the utilities are built, and the files the system starts with |
| `tools` | tools for the build machine: `pimix-cc`, `mkbootfs`, `chmem` |
| `tests` | tests for the build machine (`host`, `sh`), the simulator (`sim`) and the firmware they run |
| `trials` | experiments that settled design questions in PLAN.md |
| `third_party` | `fetch.sh`, which clones what Pimix builds from but does not contain |

## Licence

MIT; see [LICENSE](LICENSE). Programs that come from elsewhere keep their own licences.
