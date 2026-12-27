"""Types at the shell of the whole system, as someone with a terminal on the USB-C port would."""

import hashlib
import os
import re
import shutil
import tempfile
import time
import unittest

import cards
from board import BOARD, BUILD
from simulator import REPO, Simulator

UF2 = os.path.join(BUILD, "tests", "system", "system_test.uf2")
STAGE = os.path.join(BUILD, "user", "stage")
CASES = os.path.join(REPO, "tests", "sh", "cases")
# the prompt /etc/profile sets: the current directory, then a #
PROMPT = r"^/\S* # $"
# 128 and the number of SIGSEGV, which is how the shell reports a program ended by that signal
SEGV = "139"
# a command that does nothing for longer than any test lasts
IDLE = "sleep 20000000"


class SystemTest(unittest.TestCase):
    def setUp(self):
        self.sim = self.start()

    def start(self, card=None):
        """Starts the system and returns it with its shell waiting for a command."""
        # --fast sends what is written to the UART at once rather than at its baud rate
        sim = Simulator(UF2, card=card, terminal=True, args=("--fast",))
        self.addCleanup(sim.close)
        try:
            sim.expect("(?m)" + PROMPT, timeout=10)
        except AssertionError:
            # the first prompt can have gone by before the terminal was connected
            sim.send("\r")
            sim.expect("(?m)" + PROMPT, timeout=20)
        return sim

    def test_stopping_the_machine(self):
        # init is asked, and has every program end first, one that is running included
        self.sim.send("sleep 1000 & halt\r")
        self.sim.expect(r"The system is going down\.\n+The system has stopped\.\n")

        sim = self.start()
        sim.send("reboot\r")
        sim.expect(r"The system is going down\.\n+Restarting\.\n")
        sim.expect(r"(?m)Pimix \S+\n(?s:.*?)" + PROMPT, timeout=20)
        # with -f the machine stops at once, and init is not told
        sim.send("poweroff -f\r")
        sim.expect(r"poweroff -f\nPower off\.\n")
        deadline = time.monotonic() + 10
        while "powered off by the southbridge" not in sim.log:
            self.assertLess(time.monotonic(), deadline, sim.log)
            time.sleep(0.05)

    def command(self, text, timeout=30):
        """Types a command and returns what it printed, up to the next prompt."""
        self.sim.send(text + "\r")
        match = self.sim.expect("(?m)" + re.escape(text) + r"\n((?s:.*?))" + PROMPT, timeout=timeout)
        return match.group(1)

    def test_kinds_of_files(self):
        said = self.command("file /bin/ls /bin /dev/null /etc/rc /etc/motd /lib/fonts/6x10.fnt /proc/version /none")
        self.assertRegex(said, r"(?m)^/bin/ls: +Pimix program \(ARM ELF\)(, \d+ KB for heap and stack( or as little as \d+ KB)?)?, stripped$")
        for line in (r"/bin: +directory", r"/dev/null: +character special \(\d+/\d+\)", r"/etc/rc: +script for /bin/sh, ASCII text",
                     r"/etc/motd: +ASCII text", r"/lib/fonts/6x10.fnt: screen font, 6 x 10, 255 characters",
                     r"/proc/version: +ASCII text", r"/none: +cannot open: No such file or directory"):
            self.assertRegex(said, "(?m)^" + line + "$")
        self.assertEqual(self.command("echo hello | file -b -; ln -s /bin/ls /tmp/l; file /tmp/l; rm /tmp/l"),
                         "ASCII text\n/tmp/l: symbolic link to /bin/ls\n")

    def test_a_dash_for_the_standard_input(self):
        self.assertRegex(self.command("play - < /etc/motd; echo $?"), r"^play: .*\n1\n$")

    def test_a_file_that_is_not_closed(self):
        # which sort leaves to its end
        self.assertEqual(self.command("printf 'b\\na\\n' > /tmp/s; sort -o /tmp/s /tmp/s; cat /tmp/s"), "a\nb\n")

    def test_pipeline_of_programs(self):
        # the programs staged for the image, and the four this test image adds
        programs = len(os.listdir(os.path.join(STAGE, "bin"))) + 4
        self.assertEqual(self.command("ls /bin | wc -l").split(), [str(programs)])
        self.assertEqual(self.command("echo $0 $HOME $PWD $(hostname)"), "-sh /root /root pimix\n")
        self.assertEqual(self.command("uname -sm"), "Pimix rp2350\n")
        self.assertEqual(self.command("yes | head -n 2; echo $?"), "y\ny\n0\n")
        self.assertEqual(self.command("cd /tmp; pwd"), "/tmp\n")
        self.assertEqual(self.command("seq 1 2000 | sort -rn | sed -n 3p > f; cat f; rm f"), "1998\n")

    def test_an_archive_that_comes_in_small_pieces(self):
        self.assertEqual(self.command("cd /tmp; seq 1 5000 > a; echo b > b; tar cf t a b; mkdir x"), "")
        self.assertEqual(self.command("dd if=t bs=100 2>/dev/null | tar -C x -x; echo $?; cmp a x/a; cmp b x/b"), "0\n")
        # one that was cut off must not pass for a whole one
        self.assertEqual(self.command("dd if=t bs=1000 count=9 2>/dev/null | tar -C x -x; echo $?"), "tar: a: the archive ends in the middle of it\n1\n")
        self.assertEqual(self.command("cd; rm -r /tmp/a /tmp/b /tmp/t /tmp/x"), "")

    def test_one_write_longer_than_the_terminal_holds(self):
        self.assertEqual(self.command("yes xx | head -n 1500 | tr -d '\\n' > /tmp/x; wc -c < /tmp/x").strip(), "3000")
        self.assertEqual(self.command("dd if=/tmp/x bs=3000 2>/dev/null; echo"), "x" * 3000 + "\n")

    def test_what_the_kernel_says_of_itself(self):
        # long, since the simulator's clock runs ahead while nothing is typed
        self.assertRegex(self.command("sleep 1000000 &"), r"^\[1\] \d+\n$")
        listing = self.command("ps")
        self.assertRegex(listing, r"(?m)^root +1 +0 +1 S +- +\d+ +0:00 init$")
        self.assertRegex(listing, r"(?m)^root +\d+ +\d+ +\d+ S +ttyS0 +\d+ +0:00 sleep$")
        self.assertRegex(listing, r"(?m)^root +\d+ +\d+ +\d+ R +ttyS0 +\d+ +0:00 ps$")
        self.assertEqual(self.command("kill %1; wait %1; ps | grep -c sleep"), "0\n")
        memory = self.command("free")
        self.assertRegex(memory, rf"(?m)^Memory: +{BOARD.memory} +\d+ +\d+ +\d+ +\d+ +{BOARD.cache}$")
        self.assertRegex(memory, r"(?m)^Kernel: +\d+ +\d+ +\d+$")
        self.assertRegex(self.command("dmesg | head -n 3"), r"^\nPimix [-\w.+]+\ncpu: ")
        self.assertRegex(self.command("cat /proc/uptime /proc/version"), r"^\d+\.\d\d\nPimix \S+ \w+ +\d+ \d+\n$")

    def test_what_the_kernel_says_on_the_console(self):
        # the version stands out where it is shown, and is plain where it is kept
        rule = r"\x1b\[97m-{40}(\x1b\[m)?\n"
        owner = r" Copyright 2026\n Steve Gibson <steve@stevegibson\.com>\n"
        self.assertRegex(self.sim.output, rf"\n{rule} \x1b\[96mPimix [-\w.+]+(\x1b\[m)?\n{owner}{rule}\ncpu: ")
        # after the start it is only logged, until someone asks for it
        self.assertEqual(self.command("echo one > /dev/kmsg; sleep 1"), "")
        self.assertEqual(self.command("dmesg -E; echo two > /dev/kmsg; sleep 1; dmesg -D; echo three > /dev/kmsg; sleep 1"),
                         "two\n")
        self.assertEqual(self.command("dmesg | tail -n 3; dmesg -x 2>&1 | grep -c usage"), "one\ntwo\nthree\n1\n")

    def test_owners_by_number_and_by_name(self):
        # a number that /etc/passwd and /etc/group do not have is still an owner
        self.assertRegex(self.command("touch /tmp/f; chown 5:7 /tmp/f; ls -l /tmp/f"), r"^-rw-r--r-- +1 5 +7 +0 .* /tmp/f\n$")
        self.assertRegex(self.command("chown root:root /tmp/f; ls -l /tmp/f"), r"^-rw-r--r-- +1 root +root +0 .* /tmp/f\n$")
        self.assertIn("no-such-user", self.command("chown no-such-user /tmp/f"))

    def test_mounting(self):
        at_start = "none on / type tmpfs (rw)\nnone on /dev type tmpfs (rw)\nnone on /proc type proc (rw)\n"
        # /tmp, which is mounted too on a board that has it on /dev/ram0, is for test_devices
        self.assertEqual(self.command("mount | grep -v ram0"), at_start)
        self.assertEqual(self.command("grep -v ram0 /proc/mounts"), "none / tmpfs rw 0 0\nnone /dev tmpfs rw 0 0\nnone /proc proc rw 0 0\n")
        # with no card in, the file systems /etc/fstab lists for it are passed over
        self.assertEqual(self.command("mount -a; echo $?"), "0\n")
        self.assertEqual(self.command("mount /dev/sd0p2 /mnt/sd"),
                         "mount: /dev/sd0p2 on /mnt/sd: No such device or address\n")
        self.assertEqual(self.command("mount /dev/null /mnt/sd"), "mount: /dev/null on /mnt/sd: Block device required\n")
        self.assertEqual(self.command("mount -t nosuch none /mnt/sd"), "mount: nosuch: no such kind of file system\n")

        self.assertEqual(self.command("mount -t tmpfs none /mnt/sd && echo in memory > /mnt/sd/f && mkdir /mnt/sd/usr"), "")
        self.assertRegex(self.command("df /mnt/sd/f"), r"^Filesystem +1K-blocks +Used +Available +Use% +Mounted on\n"
                                                         rf"none +{BOARD.memory} +\d+ +\d+ +\d+% /mnt/sd\n$")
        # a directory mounted a second time has two names, and each leads back the way it came
        self.assertEqual(self.command("ls /lib"), "fonts\nimage\nssl\n")
        self.assertEqual(self.command("mount -o bind /mnt/sd/usr /lib; ls /lib; echo new > /lib/file; cat /mnt/sd/usr/file"),
                         "new\n")
        self.assertEqual(self.command("cd /lib; pwd; cd ..; pwd; cd /mnt/sd/usr; pwd; cd ..; pwd; cd"),
                         "/lib\n/\n/mnt/sd/usr\n/mnt/sd\n")
        self.assertEqual(self.command("mount | tail -n 2"),
                         "none on /mnt/sd type tmpfs (rw)\n/mnt/sd/usr on /lib type tmpfs (bind)\n")
        self.assertEqual(self.command("umount /mnt/sd"), "umount: /mnt/sd: Device or resource busy\n")
        self.assertEqual(self.command("umount /lib; ls /lib"), "fonts\nimage\nssl\n")
        # "mount -a" again repeats nothing that is mounted
        self.assertEqual(self.command("mkdir /mnt/sd/home; mount -a; mount -a; mount | grep -c -E 'on /(home|usr) '; "
                                      "umount /home; umount /usr"), "2\n")

        self.assertEqual(self.command("mount -o remount,ro /mnt/sd; touch /mnt/sd/x"),
                         "touch: open /mnt/sd/x: Read-only file system\n")
        self.assertEqual(self.command("mount -o remount,rw /mnt/sd; touch /mnt/sd/x; echo $?"), "0\n")
        self.assertEqual(self.command("cd /mnt/sd; umount /mnt/sd; cd"), "umount: /mnt/sd: Device or resource busy\n")
        self.assertEqual(self.command("umount /mnt/sd; ls /mnt/sd; umount /mnt/sd"),
                         "umount: /mnt/sd: nothing is mounted there\n")
        self.assertEqual(self.command("mount | grep -v ram0"), at_start)

    def test_library_calls_that_start_a_shell(self):
        self.assertEqual(self.command("calls"),
                         "WRITTEN TO A COMMAND\ncalls: 0 failures\nleft second\nleft first\n")

    def test_files_at_start(self):
        expected = {"/": "drwxr-xr-x", "/tmp": "drwxrwxrwt", "/root": "drwx------", "/bin/sh": "-rwxr-xr-x",
                    "/etc/rc": "-rwxr-xr-x", "/etc/passwd": "-rw-r--r--", "/bin/[": "lrwxrwxrwx"}
        listing = self.command("ls -ld " + " ".join(f"'{path}'" for path in expected))
        # the name is the last word of a line, or for a link the one before the arrow
        modes = {line.split(" -> ")[0].split()[-1]: line.split()[0] for line in listing.splitlines()}
        self.assertEqual(modes, expected, listing)
        self.assertEqual(self.command("[ -d /dev ] && /bin/[ -c /dev/console ] && echo yes"), "yes\n")

    def test_shell_cases(self):
        self.command("cd /test/sh")
        for script in sorted(name for name in os.listdir(CASES) if name.endswith(".sh")):
            name = script[:-3]
            if name == "large" and not BOARD.large_shell:
                continue
            with self.subTest(case=name):
                result = self.command(f"sh {name}.sh > /tmp/out 2>&1 < /dev/null; cmp -s /tmp/out {name}.out; echo $?",
                                      timeout=120)
                if result != "0\n":
                    with open(os.path.join(CASES, name + ".out")) as f:
                        self.assertEqual(self.command("cat /tmp/out"), f.read())

    def test_typing(self):
        # what the terminal does with a line before the shell sees it: erase, and end of input
        self.sim.send("ecko\x7f\x7fho typed\r")
        self.sim.expect(r"\ntyped\n")
        self.sim.expect("(?m)" + PROMPT)
        self.sim.send("\x04")
        # init starts another shell when one ends
        self.sim.expect("Welcome to Pimix")
        self.sim.expect("(?m)" + PROMPT)
        self.assertEqual(self.command("exit 3; echo no"), BOARD.greeting)
        self.assertEqual(self.command("echo back"), "back\n")

    def typed(self, text, shown):
        """Types something and waits for what it should make appear."""
        self.sim.send(text)
        return self.sim.expect(shown, timeout=20)

    def test_editing_the_line(self):
        # The shell asks the terminal how wide it is at each prompt, and a long line goes on over
        # the next row: Home goes up a row to the start of the line.
        self.sim.columns = 20
        self.typed("\r", "(?m)" + PROMPT)
        self.typed("echo 1234567890abcdefghijk" + "\x1b[1~" + "\x1b[C" * 5 + "-\r", r"\x1b\[1A\x1b\[8C")
        self.sim.expect(r"(?m)\n-1234567890abcdefghijk\n" + PROMPT)
        self.sim.columns = 80

        # Up brings a line back, Tab completes a program's name, and Ctrl-R finds a line
        self.typed("\x1b[A\r", r"(?m)\n-1234567890abcdefghijk\n" + PROMPT)
        self.typed("unam\t-s\r", r"(?m)uname -s\nPimix\n" + PROMPT)
        self.typed("\x12-123\r", r"(?m)\n-1234567890abcdefghijk\n" + PROMPT)
        self.assertEqual(
            self.command("history"),
            "    1  echo -1234567890abcdefghijk\n    2  uname -s\n    3  echo -1234567890abcdefghijk\n    4  history\n",
        )
        self.assertRegex(self.command("ls -l /root/.sh_history"), r"^-rw------- ")

        # what is typed ahead of a command is read by it, though the editor had the terminal
        # in raw mode when it came
        self.typed("read x; echo got $x\rahead\r", r"(?m)\ngot ahead\n" + PROMPT)

    def test_interrupt_key(self):
        back = r"\^C\n/\S* # $"
        # At the prompt it gives up the line being typed. The line editor reads what is typed
        # when it comes, and the key throws away what has not been read, so it waits for the text
        # to be shown first, as someone typing it would.
        self.typed("echo not this", "echo not this")
        self.typed("\x03", r"\A" + back)
        self.assertEqual(self.command("echo $?"), "130\n")
        self.typed("echo 'unfinished\r", r"\n> $")
        self.typed("more", "^more")
        self.typed("\x03", r"\A" + back)
        self.assertEqual(self.command("echo ok"), "ok\n")

        # it ends the program in the foreground, and the shell goes on
        self.typed("cat\r", r"cat\n")
        self.typed("hello\r", r"hello\nhello\n")
        self.typed("\x03", back)
        self.assertEqual(self.command("echo $?"), "130\n")

        # every program of a pipeline, and the loop a program was run by
        self.typed("yes | cat | cat > /dev/null\r", r"null\n")
        time.sleep(0.3)
        self.typed("\x03", back)
        self.typed("while true; do cat; done\r", r"done\n")
        self.typed("again\r", r"again\nagain\n")
        self.typed("\x03", back)
        # and a loop that starts nothing
        self.typed("while :; do :; done\r", r"done\n")
        time.sleep(0.3)
        self.typed("\x03", back)
        self.assertEqual(self.command("echo $?"), "130\n")

        # the quit key does the same, and the shell says so
        self.typed("cat\r", r"cat\n")
        self.typed("q\r", r"q\nq\n")
        self.typed("\x1c", r"\^\\Quit\n/\S* # $")
        self.assertEqual(self.command("echo $?"), "131\n")

        # neither reaches what is in the background
        self.assertRegex(self.command(f"{IDLE} &"), r"^\[1\] \d+\n$")
        self.typed("\x03", back)
        # at the prompt the quit key does nothing, and is not shown, as in bash
        self.sim.send("\x1c")
        self.typed("\r", r"\A\n/\S* # $")
        self.assertRegex(self.command("jobs"), rf"^\[1\]\+  Running +{IDLE}\n$")
        self.assertEqual(self.command("kill %1; wait %1; echo $?"), "143\n")
        self.assertEqual(self.command("jobs"), "")

    def test_checksums(self):
        # one program does them all, going by what it is called as
        for name in ("md5", "sha1", "sha224", "sha256", "sha384", "sha512", "sha512-224", "sha512-256"):
            try:
                want = hashlib.new(name.replace("-", "_") if "-" in name else name, b"pimix\n").hexdigest()
            except ValueError:
                continue
            self.assertEqual(self.command(f"echo pimix | {name}sum"), f"{want}  <stdin>\n")
        self.command("cd /tmp; echo pimix > a; sha256sum a > list")
        self.assertEqual(self.command("/bin/sha256sum -c list"), "a: OK\n")
        self.assertEqual(self.command("echo other > a; sha256sum -c list 2>/dev/null"), "a: FAILED\n")

    def test_programs_that_use_signals(self):
        # kill as a program of its own has the numbers the shell's has
        self.assertEqual(self.command("/bin/kill -l 148"), "TSTP\n")
        self.assertRegex(self.command(f"{IDLE} &"), r"^\[1\] \d+\n$")
        self.assertRegex(self.command("/bin/kill -STOP $!; sleep 1; jobs"), rf"^\[1\]\+  Stopped +{IDLE}\n$")
        self.assertRegex(self.command("/bin/kill -18 $!; sleep 1; jobs"), rf"^\[1\]\+  Running +{IDLE}\n$")
        self.assertEqual(self.command("/bin/kill -s USR2 $!; wait $!; echo $?"), "140\n")

        # what nohup starts is not ended by a hangup, and what it would print to the terminal
        # goes to a file
        self.assertEqual(self.command("sh -c 'kill -HUP $$; echo survived' > /tmp/n; cat /tmp/n"), "Hangup\n")
        self.assertEqual(self.command("nohup sh -c 'kill -HUP $$; echo survived' > /tmp/n; cat /tmp/n"), "survived\n")
        self.assertEqual(self.command("cd /tmp; nohup echo to a file; cat nohup.out; cd"), "to a file\n")

        # what setsid starts is in a session of its own, which has no terminal
        self.assertEqual(self.command("sh -c ': < /dev/tty && echo has one'"), "has one\n")
        self.assertEqual(self.command("setsid sh -c ': < /dev/tty || echo has none > /tmp/s' 2> /dev/null; "
                                      "sleep 1; cat /tmp/s"), "has none\n")

    def test_ed(self):
        directory = tempfile.mkdtemp(prefix="pimix-ed-")
        self.addCleanup(shutil.rmtree, directory, ignore_errors=True)
        self.sim.close()
        self.sim = self.start(cards.with_programs(directory))
        # its commands come from a pipe, and include one that starts a shell
        self.assertEqual(self.command(r"printf 'a\nhello\nworld\n.\n1s/hello/goodbye/\nw /tmp/e\nq\n' | ed; "
                                      "cat /tmp/e"), "14\ngoodbye\nworld\n")
        self.assertEqual(self.command(r"printf '1d\nw\n!echo from a shell\nq\n' | ed /tmp/e; cat /tmp/e"),
                         "14\n6\nfrom a shell\n!\nworld\n")
        # and from the terminal, where the interrupt key ends what it is doing and not ed
        self.typed("ed /tmp/e\r", r"\n6\n")
        self.typed("a\r", r"a\n")
        self.typed("\x03", r"\^C\?\n")
        self.typed("p\r", r"p\nworld\n")
        self.typed("q\r", "(?m)" + PROMPT)

    def test_job_control(self):
        stopped = r"\^Z\n\[1\]\+  Stopped +{}\n/\S* # $"
        # the stop key stops the program in the foreground, which fg takes up again
        self.typed("cat\r", r"cat\n")
        self.typed("one\r", r"one\none\n")
        self.typed("\x1a", stopped.format("cat"))
        self.assertEqual(self.command("echo $?"), "148\n")
        self.assertRegex(self.command("jobs"), r"^\[1\]\+  Stopped +cat\n$")
        self.typed("fg\r", r"fg\ncat\n")
        self.typed("two\r", r"two\ntwo\n")
        self.typed("\x04", "(?m)" + PROMPT)
        self.assertEqual(self.command("echo $?; jobs"), "0\n")

        # bg lets it run on, and fg brings it back to where the interrupt key reaches it
        job = f"{IDLE} | cat > /dev/null"
        self.typed(job + "\r", r"null\n")
        time.sleep(0.3)
        self.typed("\x1a", stopped.format(re.escape(job)))
        self.assertEqual(self.command("bg"), f"[1] {job} &\n")
        self.assertRegex(self.command("jobs"), rf"^\[1\]\+  Running +{re.escape(job)}\n$")
        self.typed("fg %1\r", r"fg %1\n" + re.escape(job) + r"\n")
        self.typed("\x03", r"\^C\n/\S* # $")
        self.assertEqual(self.command("jobs"), "")

        # signals have the numbers Linux gives them, of which 19 stops and 18 continues
        self.assertRegex(self.command(f"{IDLE} &"), r"^\[1\] \d+\n$")
        self.typed("kill -19 %1\r", "(?m)" + PROMPT)
        time.sleep(0.3)
        self.assertRegex(self.command("jobs"), rf"^\[1\]\+  Stopped +{IDLE}\n$")
        self.typed("kill -18 %1\r", "(?m)" + PROMPT)
        time.sleep(0.3)
        self.assertRegex(self.command("jobs"), rf"^\[1\]\+  Running +{IDLE}\n$")
        self.assertEqual(self.command("kill -10 %1; wait %1; echo $?; kill -l 138"), "138\nUSR1\n")
        self.assertEqual(self.command("jobs"), "")

        # what reads the terminal from the background is stopped until it is in the foreground
        self.assertRegex(self.command("cat &"), r"^\[1\] \d+\n$")
        time.sleep(0.3)
        self.assertRegex(self.command("jobs"), r"^\[1\]\+  Stopped +cat\n$")
        self.typed("fg\r", r"fg\ncat\n")
        self.typed("three\r", r"three\nthree\n")
        self.typed("\x04", "(?m)" + PROMPT)

        # two jobs, told apart by number and by how they begin
        self.typed("cat\r", r"cat\n")
        self.typed("\x1a", stopped.format("cat"))
        self.typed("yes > /dev/null\r", r"null\n")
        time.sleep(0.3)
        self.typed("\x1a", r"\^Z\n\[2\]\+  Stopped +yes > /dev/null\n/\S* # $")
        self.assertRegex(self.command("jobs"), r"^\[1\]-  Stopped +cat\n\[2\]\+  Stopped +yes > /dev/null\n$")
        self.assertEqual(self.command("kill %y; wait %2; echo $?"), "143\n")
        self.assertEqual(self.command("fg %7"), "-sh: fg: %7: no such job\n")

        # one left stopped when the shell ends is ended too, and init starts another shell
        self.sim.send("exit\r")
        self.sim.expect("Welcome to Pimix")
        self.sim.expect("(?m)" + PROMPT)
        self.assertEqual(self.command("jobs; echo none"), "none\n")

    def test_running_out_of_memory(self):
        """A program that takes all there is of something is refused more, and the system has
        it all back afterwards."""
        # the radio takes memory as it starts, and this waits until it has
        self.command("wifi")
        measure = "free > /tmp/f; tail -n 2 /tmp/f"
        before = self.command(measure)
        self.assertEqual(self.command("hog heap"), "heap: Not enough space after some memory\n")
        self.assertEqual(self.command("hog files"), "files: File descriptor value too large after some pipes\n"
                                                    "sockets: No buffer space available after some sockets\n")
        # how many processes there is room for, and how large a file, goes by the board
        said = self.command("hog processes", timeout=120)
        self.assertRegex(said, r"^processes: Not enough space after \d+\n$")
        self.assertGreaterEqual(int(said.split()[-1]), min(9, BOARD.memory // 80))
        said = self.command("hog file", timeout=120)
        self.assertRegex(said, r"^file: No space left on device after \d+ KB\n$")
        self.assertGreater(int(said.split()[-2]), BOARD.memory // 4)
        self.assertEqual(self.command(measure), before)
        self.assertEqual(self.command("echo still here; ps | grep -c sleep"), "still here\n0\n")

    def test_protection(self):
        """A program is stopped at the kernel's memory, at another process's, at the end of
        its own stack, and when it runs what it wrote."""
        if self.command("crash kernel-read > /dev/null; echo $?") == "0\n":
            self.skipTest("this picocalc-sim does not enforce memory protection")
        # the kernel refuses to fetch the other process's memory, and then the processor does
        self.assertRegex(self.command("dmesg -E; crash other; echo status $?; dmesg -D"),
                         r"^pid \d+ \(crash\) killed: MemManage, access to a protected address, pc 1[0-9a-f]{7}, "
                         rf"address {BOARD.memory_at}[0-9a-f]{{6}}\n"
                         rf"crash: the reader was ended by signal {int(SEGV) - 128}\nstatus 0\n$")
        for what in ("kernel-read", "kernel-write", "overflow", "run-data"):
            with self.subTest(what=what):
                result = self.command(f"crash {what}; echo status $?")
                self.assertIn("Segmentation fault", result)
                self.assertTrue(result.endswith(f"status {SEGV}\n"), result)
        self.assertEqual(self.command("echo still here"), "still here\n")


if __name__ == "__main__":
    unittest.main()
