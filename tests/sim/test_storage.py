"""The SD card: the card and its partitions as devices, and the file systems on it."""

import hashlib
import os
import random
import re
import shutil
import subprocess
import tempfile
import time
import unittest

from cards import SECTOR, check_ext2, check_fat, cut_off, ext2, ext2_file, ext2_state, fat, have_dosfstools, partitioned
from board import BOARD, BUILD
from simulator import REPO, UF2, Simulator

# to be searched for with (?m)
PROMPT = r"^/\S* # $"
STAGE = os.path.join(BUILD, "user", "stage")


class CardCase(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="pimix-card-")
        self.addCleanup(shutil.rmtree, self.dir, ignore_errors=True)
        self.image = os.path.join(self.dir, "card.img")
        self.first, self.second = partitioned(self.image)

    def start(self, card, keyboard=False, args=()):
        # --fast for the reason given in test_system.py
        self.sim = Simulator(UF2, card=card, terminal=True, keyboard=keyboard, args=("--fast", *args))
        self.addCleanup(self.sim.close)
        return self.sim.expect(r"(?ms)(.*)" + PROMPT, timeout=20).group(1)

    def command(self, text, timeout=30):
        self.sim.send(text + "\r")
        match = self.sim.expect("(?m)" + re.escape(text) + r"\n((?s:.*?))" + PROMPT, timeout=timeout)
        return match.group(1)


class CardTest(CardCase):
    def test_card_and_partitions(self):
        boot = self.start(self.image)
        self.assertIn("sd0: SDHC card, 64 MB\nsd0p1: 40 MB, FAT32\nsd0p2: 23 MB, Linux\n", boot)
        self.assertRegex(self.command("ls -l /dev/sd0 /dev/sd0p2"), r"^brw-rw---- .* /dev/sd0\nbrw-rw---- .* /dev/sd0p2\n$")
        self.assertEqual(self.command("cat /dev/sd0p3"), "cat: open /dev/sd0p3: No such device or address\n")
        # the last two bytes of the first sector mark a partition table
        self.assertEqual(self.command("dd if=/dev/sd0 bs=1 skip=510 count=2 2>/dev/null | od -t x1 | head -n 1").split(),
                         ["0000000", "55", "aa"])
        # a device ends where the card or the partition does
        self.assertEqual(self.command(f"dd if=/dev/sd0p2 of=/dev/null bs=512 skip={self.second[1] - 2} 2>&1 | head -n 1"),
                         "2+0 records in\n")
        self.assertEqual(self.command("dd if=/dev/zero of=/dev/sd0p1 bs=1024 seek=40960 count=1 conv=notrunc 2>&1 | head -n 1"),
                         "dd: write: No space left on device\n")

    def test_reading_and_writing(self):
        self.start(self.image)
        programs = ("sh", "kilo", "sed", "grep")
        self.assertEqual(self.command("cd /bin; cat " + " ".join(programs) + " > /tmp/big; cd"), "")
        self.assertEqual(self.command("dd if=/tmp/big of=/dev/sd0p2 bs=1000 2>/dev/null; echo $?"), "0\n")
        # the device is longer than the file, and the same as far as the file goes
        self.assertEqual(self.command("cmp /tmp/big /dev/sd0p2"), "cmp: EOF on /tmp/big\n")
        # written at a place that is not the start of a sector, through the whole card
        at = self.second[0] * SECTOR + 123457
        self.assertEqual(self.command(f"printf 'in the middle' | dd of=/dev/sd0 bs=1 seek={at} conv=notrunc 2>/dev/null; echo $?"),
                         "0\n")
        self.assertEqual(self.command("dd if=/dev/sd0p2 bs=1 skip=123457 count=13 2>/dev/null; echo"),
                         "in the middle\n")
        self.sim.close()
        written = b"".join(open(os.path.join(STAGE, "bin", name), "rb").read() for name in programs)
        expected = bytearray(written)
        expected[123457:123470] = b"in the middle"
        with open(self.image, "rb") as image:
            image.seek(self.second[0] * SECTOR)
            self.assertEqual(image.read(len(expected)), bytes(expected))

    def test_no_card(self):
        boot = self.start(None)
        self.assertNotIn("sd0", boot)
        self.assertEqual(self.command("cat /dev/sd0"), "cat: open /dev/sd0: No such device or address\n")

    def test_taking_the_card_out_and_putting_another_in(self):
        other = os.path.join(self.dir, "other.img")
        partitioned(other, megabytes=32, first_megabytes=8)
        self.start(self.image, keyboard=True)
        self.assertEqual(self.command("echo first card > /dev/sd0p2; head -n 1 /dev/sd0p2"), "first card\n")
        self.assertEqual(self.command("exec 3< /dev/sd0p2; dmesg -E"), "")

        self.sim.script("card eject")
        deadline = time.monotonic() + 10
        while "sd0: card removed" not in self.sim.output:
            if "unknown command 'card'" in self.sim.log:
                self.skipTest("this picocalc-sim cannot take the card out while it runs")
            self.assertLess(time.monotonic(), deadline, self.sim.output)
            time.sleep(0.05)
        self.assertEqual(self.command("cat /dev/sd0p2"), "cat: open /dev/sd0p2: No such device or address\n")

        self.sim.script("card insert " + other)
        self.sim.expect(r"sd0: SDHC card, 32 MB\nsd0p1: 8 MB, FAT32\nsd0p2: 23 MB, Linux\n")
        self.sim.send("\r")
        self.sim.expect("(?m)" + PROMPT)
        self.assertEqual(self.command("dd if=/dev/sd0p2 bs=1 count=5 2>/dev/null | od -t x1 | head -n 1").split(),
                         ["0000000"] + ["0"] * 5)
        # a file that was open on the first card does not read the second
        self.assertEqual(self.command("cat <&3"), "cat: read <stdin>: I/O error\n")
        self.assertEqual(self.command("echo second card > /dev/sd0p2; head -n 1 /dev/sd0p2"), "second card\n")
        self.sim.close()
        for image, start, text in ((self.image, self.second[0], b"first card\n"), (other, 18432, b"second card\n")):
            with open(image, "rb") as f:
                f.seek(start * SECTOR)
                self.assertEqual(f.read(len(text)), text)


class Ext2Test(CardCase):
    """The card's second partition with an ext2 file system that mke2fs made."""

    def setUp(self):
        super().setUp()
        tree = os.path.join(self.dir, "tree")
        os.makedirs(os.path.join(tree, "home", "guest"))
        os.makedirs(os.path.join(tree, "docs"))
        with open(os.path.join(tree, "docs", "note.txt"), "w") as note:
            note.write("kept on the card\n")
        shutil.copy(os.path.join(STAGE, "bin", "echo"), os.path.join(tree, "echo2"))
        ext2(self.image, self.second, tree)

    def check_card(self):
        status, said = check_ext2(self.image, self.second)
        self.assertEqual(status, 0, said)

    def test_files_on_the_card(self):
        boot = self.start(self.image)
        self.assertNotIn("not unmounted cleanly", boot)
        # /etc/fstab has the partition mounted, and its home directory put at /home
        self.assertEqual(self.command("mount | grep -v ram0 | tail -n 2"),
                         "/dev/sd0p2 on /mnt/sd type ext2 (rw)\n/mnt/sd/home on /home type ext2 (bind)\n")
        self.assertEqual(self.command("cat /mnt/sd/docs/note.txt; ls /home"), "kept on the card\nguest\n")
        self.assertRegex(self.command("df /mnt/sd/docs"), r"\n/dev/sd0p2 +\d+ +\d+ +\d+ +\d+% /mnt/sd\n$")
        # a file is said to be where it was reached, which here is the same file system
        self.assertRegex(self.command("df /home/guest"), r"\n/mnt/sd/home +\d+ +\d+ +\d+ +\d+% /home\n$")
        self.assertEqual(self.command("/mnt/sd/echo2 run from the card"), "run from the card\n")

        self.assertEqual(self.command("cp /bin/sh /mnt/sd/sh2; cmp /bin/sh /mnt/sd/sh2; echo $?"), "0\n")
        self.assertEqual(self.command("mkdir -p /home/guest/a/b; echo deep > /home/guest/a/b/f; cd /home/guest; ln -s a/b/f l; "
                                      "mv a/b b2; cat b2/f; cat l; ls; pwd; cd"),
                         "deep\ncat: open l: No such file or directory\na\nb2\nl\n/home/guest\n")
        self.assertEqual(self.command("rm /mnt/sd/docs/note.txt; rmdir /mnt/sd/docs; ls /mnt/sd"),
                         "echo2\nhome\nlost+found\nsh2\n")
        # in use as long as a directory of it is mounted somewhere else
        self.assertEqual(self.command("umount /mnt/sd"), "umount: /mnt/sd: Device or resource busy\n")
        self.assertEqual(self.command("umount /home; umount /dev/sd0p2; ls /mnt/sd /home"), "/home:\n\n/mnt/sd:\n")
        self.assertEqual(self.command("mount -r /dev/sd0p2 /mnt/sd; cat /mnt/sd/home/guest/b2/f; touch /mnt/sd/x"),
                         "deep\ntouch: open /mnt/sd/x: Read-only file system\n")
        self.assertEqual(self.command("umount /mnt/sd"), "")
        # -r goes along with what -o gives
        self.assertEqual(self.command("mount /dev/sd0p2 /mnt/sd; mount -r -o remount /mnt/sd; touch /mnt/sd/x; "
                                      "mount -o remount,rw /mnt/sd; touch /mnt/sd/x; rm /mnt/sd/x"),
                         "touch: open /mnt/sd/x: Read-only file system\n")
        self.assertEqual(self.command("umount /mnt/sd"), "")
        self.sim.close()
        self.check_card()
        self.assertEqual(ext2_state(self.image, self.second), "clean")
        with open(os.path.join(STAGE, "bin", "sh"), "rb") as shell:
            self.assertEqual(ext2_file(self.image, self.second, "/sh2"), shell.read())

    def test_ext4(self):
        """What "mke2fs -t ext4" makes is read and written, and programs on it run."""
        tree = os.path.join(self.dir, "tree")
        contents = random.Random(4).randbytes(3000000)
        with open(os.path.join(tree, "docs", "large"), "wb") as f:
            f.write(contents)
        for i in range(100):
            with open(os.path.join(tree, "docs", f"a-name-of-some-length-{i}"), "w") as f:
                f.write(str(i))
        ext2(self.image, self.second, tree, kind="ext4")
        boot = self.start(self.image)
        self.assertIn("/dev/sd0p2 on /mnt/sd type ext4 (rw)\n", self.command("mount"), boot)
        self.assertEqual(self.command("cat /mnt/sd/docs/note.txt; /mnt/sd/echo2 run from the card"),
                         "kept on the card\nrun from the card\n")
        self.assertEqual(self.command("sha256sum < /mnt/sd/docs/large", timeout=60).split()[0],
                         hashlib.sha256(contents).hexdigest())
        self.assertEqual(self.command("cd /mnt/sd; cp docs/large copy; mkdir new; mv docs/note.txt new; rm docs/large; ln -s copy l; cd",
                                      timeout=60), "")
        self.assertEqual(self.command("echo more >> /mnt/sd/new/note.txt; cat /mnt/sd/new/note.txt; ls /mnt/sd/docs | wc -l"),
                         "kept on the card\nmore\n100\n")
        self.assertEqual(self.command("mount -o remount,ro /mnt/sd; touch /mnt/sd/x"),
                         "touch: open /mnt/sd/x: Read-only file system\n")
        self.assertEqual(self.command("fsck.ext4 -n -f /dev/sd0p2 | grep -v '^/dev/sd0p2: [0-9]*/[0-9]* files'"), "")
        self.assertEqual(self.command("mount -o remount,rw /mnt/sd; rm -r /mnt/sd/docs; umount /home; umount /mnt/sd", timeout=60), "")
        self.sim.close()
        self.check_card()
        self.assertEqual(ext2_state(self.image, self.second), "clean")
        self.assertEqual(ext2_file(self.image, self.second, "/copy"), contents)
        self.assertEqual(ext2_file(self.image, self.second, "/new/note.txt"), b"kept on the card\nmore\n")

    def test_etc_on_the_card(self):
        tree = os.path.join(self.dir, "tree")
        shutil.copytree(os.path.join(STAGE, "etc"), os.path.join(tree, "etc"))
        os.remove(os.path.join(tree, "etc", "motd"))
        # a line of the card's fstab of its own is mounted at start, and the card's rc is not run
        with open(os.path.join(tree, "etc", "fstab"), "a") as f:
            f.write("/mnt/sd/docs  /mnt/ram  none  bind,nofail\n")
        with open(os.path.join(tree, "etc", "rc"), "w") as f:
            f.write("echo the card's rc ran > /tmp/card-rc\n")
        ext2(self.image, self.second, tree)
        boot = self.start(self.image)
        self.assertNotIn("Welcome", boot)
        mounts = self.command("mount")
        self.assertIn("/mnt/sd/etc on /etc type ext2 (bind)\n", mounts)
        self.assertIn("/mnt/sd/docs on /mnt/ram type ext2 (bind)\n", mounts)
        self.assertEqual(self.command("cat /mnt/ram/note.txt; ls /tmp"), "kept on the card\n")
        # /etc is the card's directory, not a copy of it
        self.assertEqual(self.command("echo pocket > /etc/hostname; cat /mnt/sd/etc/hostname"), "pocket\n")
        # the firmware's is under it, and comes back into sight while the card's is put aside
        self.assertEqual(self.command("umount /etc; ls /etc/motd; grep -c docs /etc/fstab"), "/etc/motd\n0\n")
        self.assertEqual(self.command("mount /etc; ls /etc/motd 2>&1; cat /etc/hostname"),
                         "ls: lstat /etc/motd: No such file or directory\npocket\n")

    def test_root_on_the_card(self):
        tree = os.path.join(self.dir, "tree")
        os.makedirs(os.path.join(tree, "root"))
        os.chmod(os.path.join(tree, "root"), 0o700)
        with open(os.path.join(tree, "root", ".sh_history"), "w") as f:
            f.write("echo from an earlier start\n")
        ext2(self.image, self.second, tree)
        self.start(self.image)
        self.assertIn("/mnt/sd/root on /root type ext2 (bind)\n", self.command("mount"))
        self.assertRegex(self.command("ls -ld /root"), r"^drwx------ ")
        # root's history from before is there, and what is typed now goes on the card
        self.sim.send("\x1b[A" * 3 + "\r")
        self.sim.expect(r"(?m)\nfrom an earlier start\n" + PROMPT)
        self.assertEqual(self.command("cat /mnt/sd/root/.sh_history"),
                         "echo from an earlier start\nmount\nls -ld /root\necho from an earlier start\n"
                         "cat /mnt/sd/root/.sh_history\n")

    def test_usr_on_the_card(self):
        tree = os.path.join(self.dir, "tree")
        os.makedirs(os.path.join(tree, "usr", "bin"))
        os.makedirs(os.path.join(tree, "usr", "share", "fonts"))
        shutil.copy(os.path.join(STAGE, "bin", "echo"), os.path.join(tree, "usr", "bin", "say"))
        shutil.copy(os.path.join(STAGE, "lib", "fonts", "HP8x8.fnt"), os.path.join(tree, "usr", "share", "fonts", "mine.fnt"))
        ext2(self.image, self.second, tree)
        self.start(self.image)
        self.assertIn("/mnt/sd/usr on /usr type ext2 (bind)\n", self.command("mount"))
        self.assertEqual(self.command("say found in /usr/bin; command -v say"), "found in /usr/bin\n/usr/bin/say\n")
        # a font of the card's own, and one of the firmware's with the card's /usr in place
        self.assertEqual(self.command("setfont mine; stty size < /dev/tty0"), "40 40\n")
        self.assertEqual(self.command("setfont 6x10; stty size < /dev/tty0"), "32 53\n")

    def test_programs_on_the_card(self):
        self.start(self.image)
        size = os.path.getsize(os.path.join(STAGE, "bin", "sleep"))
        listing = lambda: self.command("tail -n +2 /proc/programs | cut -d ' ' -f 3-")
        self.assertEqual(self.command("cp /bin/sleep /mnt/sd/nap; cp /bin/true /mnt/sd/answer; tail -n +2 /proc/programs"), "")
        before = int(self.command("df / | tail -n 1").split()[2])

        # the file is in memory once for both, and each has only its own data besides
        self.assertRegex(self.command("/mnt/sd/nap 1000 & /mnt/sd/nap 1000 &"), r"^\[1\] \d+\n\[2\] \d+\n$")
        self.assertEqual(listing(), f"{size} 2\n")
        used = int(self.command("df / | tail -n 1").split()[2]) - before
        pages = -(-size // 4096) * 4
        self.assertGreaterEqual(used, pages)
        self.assertLess(used, 2 * pages + 150)

        # kept after its last run, until the file is written
        self.assertEqual(self.command("/mnt/sd/answer; echo $?"), "0\n")
        self.assertEqual(listing(), f"{size} 2\n{os.path.getsize(os.path.join(STAGE, 'bin', 'true'))} 0\n")
        self.assertEqual(self.command("cp /bin/false /mnt/sd/answer; tail -n +2 /proc/programs | wc -l"), "1\n")
        self.assertEqual(self.command("/mnt/sd/answer; echo $?"), "1\n")

        # what is running goes on running when its file is removed, and is gone when it ends
        self.assertEqual(self.command("rm /mnt/sd/nap; kill %1; wait %1; echo $?"), "143\n")
        self.assertEqual(listing(), f"{size} 1\n{os.path.getsize(os.path.join(STAGE, 'bin', 'false'))} 0\n")
        self.assertEqual(self.command("kill %2; wait %2; umount /home; umount /mnt/sd; tail -n +2 /proc/programs"), "")

    def test_a_card_from_mkcard(self):
        if not any(shutil.which("mkfs.fat", path=path) for path in (None, "/usr/sbin:/sbin")):
            self.skipTest("mkfs.fat is not installed")
        tree = os.path.join(self.dir, "files")
        os.makedirs(os.path.join(tree, "mnt", "sd", "home"))
        with open(os.path.join(tree, "mnt", "sd", "home", "note"), "w") as note:
            note.write("made on another machine\n")
        image = os.path.join(self.dir, "made.img")
        for kind in ("ext2", "ext4"):
            subprocess.run([os.path.join(REPO, "tools", "mkcard"), "-s", "80", "-f", "40", "-t", kind, image, tree],
                           check=True, capture_output=True)
            boot = self.start(image)
            self.assertIn("sd0: SDHC card, 80 MB\nsd0p1: 40 MB, FAT32\nsd0p2: 39 MB, Linux\n", boot)
            self.assertEqual(self.command("mount | grep -v ram0 | tail -n 3"), f"/dev/sd0p2 on /mnt/sd type {kind} (rw)\n"
                             f"/dev/sd0p1 on /mnt/fat type vfat (rw)\n/mnt/sd/home on /home type {kind} (bind)\n")
            self.assertRegex(self.command("cat /home/note; ls -l /home/note"),
                             r"^made on another machine\n-rw-r--r-- +1 root +root +24 .* /home/note\n$")
            self.sim.close()

    def test_stopping_the_machine_leaves_the_card_clean(self):
        self.start(self.image)
        self.assertEqual(self.command("echo saved > /mnt/sd/file"), "")
        self.sim.send("reboot\r")
        self.sim.expect(r"The system is going down\.\n+Restarting\.\n")
        boot = self.sim.expect(r"(?ms)Pimix \S+\n(.*?)" + PROMPT, timeout=20).group(1)
        self.assertNotIn("not unmounted cleanly", boot)
        self.assertEqual(self.command("cat /mnt/sd/file"), "saved\n")
        self.sim.send("halt\r")
        self.sim.expect(r"The system is going down\.\n+The system has stopped\.\n")
        self.sim.close()
        self.check_card()
        self.assertEqual(ext2_state(self.image, self.second), "clean")

    def test_a_power_cut(self):
        self.start(self.image)
        self.assertEqual(self.command("echo saved > /mnt/sd/file; sync"), "")
        self.sim.close()
        # what sync had put on the card is whole, though the card was never unmounted
        self.check_card()
        self.assertEqual(ext2_state(self.image, self.second), "not clean")
        # it is marked as needing a check, which it gets at the next start before it is used
        boot = self.start(self.image)
        self.assertRegex(boot, r"(?m)^/dev/sd0p2: \d+/\d+ files, \d+/\d+ blocks$")
        self.assertNotIn("was not unmounted cleanly", boot)
        self.assertEqual(self.command("cat /mnt/sd/file"), "saved\n")
        self.assertEqual(self.command("umount /home; umount /mnt/sd"), "")
        self.sim.close()
        self.assertEqual(ext2_state(self.image, self.second), "clean")

    def test_the_largest_partition_checked_at_start(self):
        self.check_the_largest("ext2", "rw")

    def test_the_largest_ext4_partition_checked_at_start(self):
        self.check_the_largest("ext4", "rw")

    def check_the_largest(self, kind, how):
        """512 MB in blocks of 1 KB is what fsck.ext2 has the memory for on every board."""
        big, tree = os.path.join(self.dir, "big.img"), os.path.join(self.dir, "tree")
        for i in range(8000):
            if i % 100 == 0:
                os.makedirs(os.path.join(tree, f"d{i // 100}"))
            with open(os.path.join(tree, f"d{i // 100}", f"f{i}"), "w") as f:
                f.write(str(i))
        partition = partitioned(big, megabytes=40 + 513)[1]
        ext2(big, partition, tree, ("-b", "1024", "-i", "4096"), kind=kind)
        # the state in the superblock says that it was not unmounted
        with open(big, "r+b") as image:
            image.seek(partition[0] * SECTOR + 1024 + 58)
            image.write(bytes(2))
        self.sim = Simulator(UF2, card=big, terminal=True, args=("--fast",))
        self.addCleanup(self.sim.close)
        boot = self.sim.expect(r"(?ms)(.*)" + PROMPT, timeout=120).group(1)
        self.assertRegex(boot, r"(?m)^/dev/sd0p2: 80\d\d/131\d\d\d files, \d+/5\d{5} blocks")
        self.assertIn(f"/dev/sd0p2 on /mnt/sd type {kind} ({how})\n", self.command("mount"), boot)
        self.assertEqual(self.command("cat /mnt/sd/d79/f7999; echo"), "7999\n")

    def test_a_journal_written_back_at_start(self):
        tree = os.path.join(self.dir, "tree")
        for name in ("old", "new"):
            with open(os.path.join(self.dir, name), "w") as f:
                f.write(f"the {name} one\n" * 1000)
        shutil.copy(os.path.join(self.dir, "old"), os.path.join(tree, "goes"))
        for kind in ("ext4", "ext3"):
            cut_off(self.image, self.second, tree, f"mkdir d\nwrite {self.dir}/new d/comes\nrm goes\n", kind=kind)
            boot = self.start(self.image)
            self.assertRegex(boot, r"/dev/sd0p2: was not unmounted; \d+ blocks were written back from its journal\n")
            self.assertNotIn("damaged", boot)
            self.assertIn("/dev/sd0p2 on /mnt/sd type " + {"ext4": "ext4", "ext3": "ext2"}[kind] + " (rw)", self.command("mount"))
            self.assertEqual(self.command("ls -d /mnt/sd/d; ls /mnt/sd/goes"),
                             "/mnt/sd/d\nls: lstat /mnt/sd/goes: No such file or directory\n")
            self.assertEqual(self.command("sort -u /mnt/sd/d/comes"), "the new one\n")
            self.assertEqual(self.command("umount /home; umount /mnt/sd; fsck.ext4 -f /dev/sd0p2 | grep -c :"), "1\n")
            self.sim.close()
            self.check_card()

    def test_power_lost_during_a_copy(self):
        self.lose_power_during_a_copy("ext2")

    def test_power_lost_during_a_copy_with_a_journal(self):
        for kind in ("ext4", "ext3"):
            ext2(self.image, self.second, os.path.join(self.dir, "tree"), kind=kind)
            self.lose_power_during_a_copy({"ext4": "ext4", "ext3": "ext2"}[kind])

    def lose_power_during_a_copy(self, kind):
        journal = BOARD.journal and self.id().endswith("journal")
        for n, wait in enumerate((0.05, 0.2, 0.6)):
            boot = self.start(self.image)
            self.assertNotIn("needs more than", boot)
            self.assertIn(f"/dev/sd0p2 on /mnt/sd type {kind} (rw)\n", self.command("mount"))
            if n:
                self.assertEqual(self.command("cat /mnt/sd/kept*"), "".join(f"kept {i}\n" for i in range(n)))
                if journal:
                    self.assertIn("were written back from its journal\n", boot)
                    self.assertNotIn("damaged", boot)
            self.assertEqual(self.command(f"echo kept {n} > /mnt/sd/kept{n}; sync"), "")
            # written to the card as it goes, so that the end comes with changes half made
            self.sim.send("(while :; do sync; done) & while :; do rm -rf /mnt/sd/copy; cp -r /bin /mnt/sd/copy; done\r")
            time.sleep(wait)
            self.sim.close()
        boot = self.start(self.image)
        self.assertNotIn("needs more than", boot)
        self.assertEqual(self.command("cat /mnt/sd/docs/note.txt; rm -rf /mnt/sd/copy; umount /home; umount /mnt/sd"),
                         "kept on the card\n")
        self.sim.close()
        self.check_card()
        self.assertEqual(ext2_state(self.image, self.second), "clean")


class ClockTest(CardCase):
    def test_the_time_after_the_power_is_cut_off(self):
        tree = os.path.join(self.dir, "tree")
        os.makedirs(os.path.join(tree, "var"))
        ext2(self.image, self.second, tree)
        self.start(self.image)
        self.command("echo 2000000000 > /dev/rtc")
        self.assertEqual(self.command("sleep 3000; cat /var/lib/clock"), "cat: open /var/lib/clock: No such file or directory\n")
        self.command("sleep 700", timeout=60)
        saved = int(self.command("cat /var/lib/clock"))
        self.assertAlmostEqual(saved, 2000003600, delta=60)
        # another hour, and what is saved then reaches the card by itself
        self.command("sleep 3600", timeout=60)
        self.sim.close()
        self.start(self.image)
        self.assertAlmostEqual(int(self.command("date +%s")), saved + 3600, delta=60)


class FatTest(CardCase):
    def setUp(self):
        super().setUp()
        if not have_dosfstools():
            self.skipTest("dosfstools is not installed")
        fat(self.image, self.first)
        ext2(self.image, self.second)

    def check_card(self):
        status, said = check_fat(self.image, self.first)
        self.assertEqual(status, 0, said)

    def test_files_on_the_fat_partition(self):
        boot = self.start(self.image)
        self.assertNotIn("mount:", boot)
        self.assertIn("/dev/sd0p1 on /mnt/fat type vfat (rw)\n", self.command("mount"))
        # names keep their capitals and are found whatever capitals are asked for
        self.assertEqual(self.command('echo "for the PC" > "/mnt/fat/A long name.txt"; cat "/mnt/fat/a LONG name.TXT"'),
                         "for the PC\n")
        self.assertEqual(self.command("mkdir /mnt/fat/dir; cp /bin/sh /mnt/fat/dir/sh.bin; cmp /bin/sh /mnt/fat/dir/SH.BIN; echo $?"),
                         "0\n")
        self.assertEqual(self.command("ls /mnt/fat /mnt/fat/dir"), "/mnt/fat:\nA long name.txt\ndir\n\n/mnt/fat/dir:\nsh.bin\n")
        self.assertRegex(self.command("df /mnt/fat"), r"\n/dev/sd0p1 +\d+ +\d+ +\d+ +\d+% /mnt/fat\n$")
        # what FAT has no place for
        self.assertIn("Not owner", self.command("ln -s dir /mnt/fat/link"))
        self.assertIn("Not owner", self.command("chown 5 /mnt/fat/dir"))
        self.assertEqual(self.command("mv /mnt/fat/dir/sh.bin /mnt/fat/Shell; rmdir /mnt/fat/dir; ls /mnt/fat"),
                         "A long name.txt\nShell\n")

        self.sim.send("reboot\r")
        self.sim.expect(r"The system is going down\.\n+Restarting\.\n")
        boot = self.sim.expect(r"(?ms)Pimix \S+\n(.*?)" + PROMPT, timeout=20).group(1)
        self.assertNotIn("not unmounted cleanly", boot)
        self.assertEqual(self.command("cat '/mnt/fat/A long name.txt'; cmp /bin/sh /mnt/fat/shell; echo $?"), "for the PC\n0\n")
        self.assertEqual(self.command("umount /mnt/fat"), "")
        self.sim.close()
        self.check_card()

    def test_a_power_cut(self):
        self.start(self.image)
        self.assertEqual(self.command("echo saved > /mnt/fat/file; sync"), "")
        self.sim.close()
        boot = self.start(self.image)
        self.assertIn("/dev/sd0p1: was not unmounted cleanly; checking it\n", boot)
        # it is in order by the time the kernel sees it
        self.assertNotIn("check it with fsck.fat", boot)
        self.assertEqual(self.command("cat /mnt/fat/file; umount /mnt/fat; fsck.fat /dev/sd0p1"), "saved\n/dev/sd0p1: clean\n")
        self.sim.close()
        status, said = check_fat(self.image, self.first)
        self.assertEqual(status, 0, said)

    def test_missing_contents_are_saved(self):
        """A file whose entry has lost its contents has them saved as another file at the next start."""
        self.start(self.image)
        self.assertEqual(self.command("echo precious > /mnt/fat/ONE.TXT; sync"), "")
        self.sim.close()
        with open(self.image, "r+b") as image:
            image.seek(self.first[0] * SECTOR)
            data = image.read(4 * 1024 * 1024)
            image.seek(self.first[0] * SECTOR + data.index(b"ONE     TXT") + 26)
            image.write(bytes(2))
        boot = self.start(self.image)
        self.assertRegex(boot, r"ONE.TXT has a size but no contents: fixed\n(?s:.*) as /FSCK0000.REC\n")
        self.assertNotIn("can be read but not written", boot)
        self.assertEqual(self.command("head -n 1 /mnt/fat/FSCK0000.REC; umount /mnt/fat"), "precious\n")
        self.sim.close()
        status, said = check_fat(self.image, self.first)
        self.assertEqual(status, 0, said)

    def test_what_is_left_to_the_user(self):
        """Two files with the same clusters are not put right at a start, and the partition is not written."""
        self.start(self.image)
        self.assertEqual(self.command("cd /mnt/fat; dd if=/bin/sh of=ONE.BIN bs=512 count=20 2> /dev/null; "
                                      "dd if=/bin/sh of=TWO.BIN bs=512 count=9 2> /dev/null; cd; sync"), "")
        self.sim.close()
        with open(self.image, "r+b") as image:
            image.seek(self.first[0] * SECTOR)
            data = image.read(4 * 1024 * 1024)
            one, two = (data.index(name + b"BIN") for name in (b"ONE     ", b"TWO     "))
            cluster = int.from_bytes(data[one + 26:one + 28], "little") + 1
            image.seek(self.first[0] * SECTOR + two + 26)
            image.write(cluster.to_bytes(2, "little"))
        boot = self.start(self.image)
        self.assertIn("TWO.BIN has clusters that another file has too; to be copied: not fixed\n", boot)
        self.assertIn("/dev/sd0p1 can be read but not written until fsck.fat has put it right: see man fsck.fat\n", boot)
        self.assertIn("/dev/sd0p1 on /mnt/fat type vfat (ro)\n", self.command("mount"))
        self.assertIn("is mounted", self.command("fsck.fat -y /dev/sd0p1"))
        self.assertRegex(self.command("umount /mnt/fat; fsck.fat -y /dev/sd0p1; echo $?; mount -a; "
                                      "cmp /mnt/fat/ONE.BIN /mnt/fat/TWO.BIN; umount /mnt/fat"),
                         r"to be copied: fixed\n(?s:.*) put right\n1\n.* differ")
        self.sim.close()
        status, said = check_fat(self.image, self.first)
        self.assertEqual(status, 0, said)


class ToolsTest(CardCase):
    def test_making_a_card_on_the_device(self):
        if not have_dosfstools():
            self.skipTest("dosfstools is not installed")
        blank = os.path.join(self.dir, "blank.img")
        with open(blank, "wb") as image:
            image.truncate(64 * 1024 * 1024)
        boot = self.start(blank)
        self.assertIn("sd0: SDHC card, 64 MB\n", boot)
        self.assertNotIn("sd0p1", boot)

        # a new table; a partition of 40 MB, given FAT32's type; another of the rest
        said = self.command(r"printf 'o\nn\n\n\n+40M\nt\nc\nn\n\n\n\nw\n' | fdisk /dev/sd0")
        self.assertTrue(said.endswith("The partition table has been written.\n"), said)
        self.assertRegex(self.command("fdisk -l"), r"/dev/sd0p1 +2048 +83967 +81920 +40M +c W95 FAT32 \(LBA\)\n"
                                                   r"/dev/sd0p2 +83968 +131071 +47104 +23M +83 Linux\n$")
        self.assertEqual(self.command("mkfs.fat -n PICOCALC /dev/sd0p1"),
                         "/dev/sd0p1: FAT32, 80628 clusters of 512 bytes, label PICOCALC\n")
        self.assertRegex(self.command("mkfs.ext2 /dev/sd0p2"), r"^/dev/sd0p2: 23552 blocks of 1024 bytes in 3 groups, \d+ inodes\n$")
        self.assertEqual(self.command("fsck.ext2 -f /dev/sd0p2; echo $?"), "/dev/sd0p2: 11/5904 files, 762/23552 blocks\n0\n")
        # once for the partitions, and again for the directories that one of them now has
        self.assertEqual(self.command("mount -a; mkdir /mnt/sd/home /mnt/sd/usr; mount -a; mount | tail -n 4"),
                         "/dev/sd0p2 on /mnt/sd type ext2 (rw)\n/dev/sd0p1 on /mnt/fat type vfat (rw)\n"
                         "/mnt/sd/usr on /usr type ext2 (bind)\n/mnt/sd/home on /home type ext2 (bind)\n")
        self.assertEqual(self.command("echo kept > /home/note; echo carried > /mnt/fat/note.txt"), "")
        self.assertIn("is mounted", self.command("mkfs.ext2 /dev/sd0p2"))
        self.assertIn("is mounted", self.command("mkfs.fat /dev/sd0p1"))
        self.sim.send("halt\r")
        self.sim.expect(r"The system is going down\.\n+The system has stopped\.\n")
        self.sim.close()

        first, second = (2048, 81920), (83968, 47104)
        status, said = check_fat(blank, first)
        self.assertEqual(status, 0, said)
        status, said = check_ext2(blank, second)
        self.assertEqual(status, 0, said)
        self.assertEqual(ext2_state(blank, second), "clean")
        self.assertEqual(ext2_file(blank, second, "/home/note"), b"kept\n")

    def test_making_ext4_on_the_device(self):
        self.start(self.image)
        self.assertRegex(self.command("mkfs.ext4 -L pimix /dev/sd0p2"),
                         r"^/dev/sd0p2: 23552 blocks of 1024 bytes in 3 groups, \d+ inodes\n$")
        self.assertRegex(self.command("fsck.ext4 -f /dev/sd0p2"), r"^/dev/sd0p2: 11/\d+ files, \d+/23552 blocks\n$")
        self.assertEqual(self.command("mount /dev/sd0p2 /mnt/sd; mount | grep sd0p2; mkdir /mnt/sd/d; cp /bin/* /mnt/sd/d; sync",
                                      timeout=60),
                         "/dev/sd0p2 on /mnt/sd type ext4 (rw)\n")
        self.sim.send("rm -r /mnt/sd/d & cat /bin/* > /mnt/sd/all; sync\r")
        time.sleep(0.2)
        self.sim.close()
        boot = self.start(self.image)
        self.assertNotIn("needs more than", boot)
        if BOARD.journal:
            self.assertIn("were written back from its journal\n", boot)
        self.assertEqual(self.command("echo kept > /mnt/sd/note; umount /mnt/sd"), "")
        self.sim.close()
        status, said = check_ext2(self.image, self.second)
        self.assertEqual(status, 0, said)
        self.assertEqual(ext2_state(self.image, self.second), "clean")
        self.assertEqual(ext2_file(self.image, self.second, "/note"), b"kept\n")

    def test_a_card_cut_off_in_the_middle_of_writing(self):
        ext2(self.image, self.second)
        self.start(self.image)
        # files that are not touched again, and some that will be
        self.assertEqual(self.command("mkdir /mnt/sd/keep /mnt/sd/work; cp /bin/sh /bin/sed /mnt/sd/keep; "
                                      "for i in 1 2 3 4 5 6 7 8; do cp /bin/ls /mnt/sd/work/f$i; done; umount /mnt/sd"), "")
        self.sim.close()
        with open(self.image, "rb") as image:
            before = image.read()

        self.start(self.image)
        self.assertEqual(self.command("cd /mnt/sd/work; rm f1 f3 f5; mkdir d; mv f2 d; cp /bin/kilo d/big; ln f4 hard; "
                                      "ln -s f6 soft; for i in 1 2 3 4 5 6; do cp /bin/cat n$i; done; cd; sync"), "")
        self.sim.close()
        with open(self.image, "rb") as image:
            after = image.read()

        # What a loss of power in the middle of all that could leave: some of the sectors
        # written and some not. The superblock is written, since the driver puts the mark
        # that says the file system is in use on the card before it changes anything else.
        start, count = self.second
        changed = [s for s in range(start + 4, start + count)
                   if before[s * SECTOR:(s + 1) * SECTOR] != after[s * SECTOR:(s + 1) * SECTOR]]
        self.assertGreater(len(changed), 200)
        for seed in range(4):
            cut = bytearray(after)
            for s in random.Random(seed).sample(changed, len(changed) // 2):
                cut[s * SECTOR:(s + 1) * SECTOR] = before[s * SECTOR:(s + 1) * SECTOR]
            with open(self.image, "wb") as image:
                image.write(cut)
            status, said = check_ext2(self.image, self.second)
            self.assertNotEqual(status, 0, "the image that was made has nothing wrong with it")

            # the check at start-up puts it right, and what was not being written is whole
            boot = self.start(self.image)
            self.assertRegex(boot, r"(?m)^/dev/sd0p2: .*: fixed$")
            self.assertRegex(boot, r"(?m)^/dev/sd0p2: \d+/\d+ files, \d+/\d+ blocks, \d+ problems put right$")
            self.assertNotIn("needs more than", boot)
            self.assertNotIn("sd0p2: was not unmounted cleanly; check it with fsck.ext2", boot)
            self.assertIn("/dev/sd0p2 on /mnt/sd type ext2 (rw)\n", self.command("mount"))
            self.assertEqual(self.command("cmp /bin/sh /mnt/sd/keep/sh; cmp /bin/sed /mnt/sd/keep/sed; echo $?"), "0\n")
            self.assertEqual(self.command("echo more > /mnt/sd/work/more; rm -r /mnt/sd/work; umount /mnt/sd"), "")
            self.sim.close()
            status, said = check_ext2(self.image, self.second)
            self.assertEqual(status, 0, f"seed {seed}: {said}")
            self.assertEqual(ext2_state(self.image, self.second), "clean")


if __name__ == "__main__":
    unittest.main()
