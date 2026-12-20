"""The SD card: the card and its partitions as devices."""

import os
import re
import shutil
import tempfile
import time
import unittest

from cards import SECTOR, partitioned
from simulator import REPO, UF2, Simulator

# to be searched for with (?m)
PROMPT = r"^/\S* # $"
STAGE = os.path.join(REPO, "build", "user", "stage")


class CardTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="pimix-card-")
        self.addCleanup(shutil.rmtree, self.dir, ignore_errors=True)
        self.image = os.path.join(self.dir, "card.img")
        self.first, self.second = partitioned(self.image)

    def start(self, card, keyboard=False):
        # --fast for the reason given in test_system.py
        self.sim = Simulator(UF2, card=card, terminal=True, keyboard=keyboard, args=("--fast",))
        self.addCleanup(self.sim.close)
        return self.sim.expect(r"(?ms)(.*)" + PROMPT, timeout=20).group(1)

    def command(self, text, timeout=30):
        self.sim.send(text + "\r")
        match = self.sim.expect("(?m)" + re.escape(text) + r"\n((?s:.*?))" + PROMPT, timeout=timeout)
        return match.group(1)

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
        programs = ("sh", "kilo", "sed", "ed")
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
        self.assertEqual(self.command("exec 3< /dev/sd0p2"), "")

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


if __name__ == "__main__":
    unittest.main()
