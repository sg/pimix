"""A card that is busy for a long time in the middle of a write, and what is said when a write fails for good."""

import os
import random
import subprocess

from board import needs
from cards import check_ext2, ext2, ext2_file, ext2_state
from simulator import SIM
from test_storage import CardCase


class BusyCardCase(CardCase):
    def setUp(self):
        super().setUp()
        if "--card-busy" not in subprocess.run([SIM, "--help"], capture_output=True, text=True).stdout:
            self.skipTest("picocalc-sim is too old to have --card-busy")


class SlowCardTest(BusyCardCase):
    """A card that stops for a while to put its flash in order, as real ones do in a long run of writes."""

    def test_a_card_that_is_busy_for_long(self):
        self.copy_with_pauses("ext2")

    def test_ext4_on_a_card_that_is_busy_for_long(self):
        self.copy_with_pauses("ext4")

    def test_a_write_that_only_fails_with_others(self):
        """Blocks written together are tried again a few at a time, by when this card has come back."""
        data = random.Random(2).randbytes(150001)
        tree = os.path.join(self.dir, "tree")
        os.makedirs(tree)
        with open(os.path.join(tree, "data"), "wb") as f:
            f.write(data)
        ext2(self.image, self.second, tree)
        self.start(self.image, args=("--card-busy", "35000:215"))
        self.assertRegex(self.command("cp /mnt/sd/data /mnt/sd/copy; sync; echo $?", timeout=90), r"sd0: error writing .*\n(.*\n)*0\n$")
        self.assertEqual(self.command("dmesg | grep -c lost; umount /mnt/sd; echo $?", timeout=90), "0\n0\n")
        self.sim.close()
        self.assertEqual(ext2_file(self.image, self.second, "/copy"), data)
        status, said = check_ext2(self.image, self.second)
        self.assertEqual(status, 0, said)

    def copy_with_pauses(self, kind):
        data = random.Random(1).randbytes(150001)
        tree = os.path.join(self.dir, "tree")
        os.makedirs(tree)
        with open(os.path.join(tree, "data"), "wb") as f:
            f.write(data)
        ext2(self.image, self.second, tree, kind=kind)
        # an odd count has the pauses begin at every place in the eight blocks that are written together
        self.start(self.image, args=("--card-busy", "2500:37"))
        self.assertEqual(self.command("cp /mnt/sd/data /mnt/sd/copy; echo $?; umount /mnt/sd; echo $?", timeout=90), "0\n0\n")
        self.assertEqual(self.command("dmesg | grep -c -e lost -e 'sd0: error'"), "0\n")
        self.assertGreater(self.sim.log.count("SD card: busy for 2500 ms"), 5)
        self.sim.close()
        self.assertEqual(ext2_file(self.image, self.second, "/copy"), data)
        status, said = check_ext2(self.image, self.second)
        self.assertEqual(status, 0, said)


class LostWritesTest(BusyCardCase):
    """Writes that fail after the program that made them was told that all was well."""

    def setUp(self):
        super().setUp()
        ext2(self.image, self.second)

    def lose_something(self):
        """Has the card stop for longer than the kernel tries to write to it, a little after some file was written."""
        self.start(self.image, args=("--card-busy", "60000:215"))
        # 170 to 180 blocks have been written once the first file has, and some 70 more go with the second
        self.assertEqual(self.command("dd if=/dev/zero of=/mnt/sd/a bs=1024 count=60 2>/dev/null; sync; echo $?"), "0\n")
        said = self.command("dd if=/dev/zero of=/mnt/sd/b bs=1024 count=20 2>/dev/null; echo $?; sleep 100", timeout=130)
        self.assertRegex(said, r"^0\n(.*\n)*sd0p2: sectors from \d+ could not be written \(error 5\) and are lost\n")

    def test_sync_tells(self):
        self.lose_something()
        self.assertEqual(self.command("sync; echo $?"),
                         "sync: not all that was written has reached the card (see dmesg): I/O error\n1\n")
        # once is enough
        self.assertEqual(self.command("sync; echo $?"), "0\n")
        # the card is of use again
        self.assertEqual(self.command("echo later > /mnt/sd/c; umount /mnt/sd; echo $?"), "0\n")
        self.sim.close()
        self.assertEqual(ext2_file(self.image, self.second, "/c"), b"later\n")

    def test_the_card_is_checked_after_it(self):
        self.lose_something()
        self.assertEqual(self.command("umount /mnt/sd; echo $?; grep -c /mnt/sd /proc/mounts"),
                         "umount: /mnt/sd: not all that was written there has reached the device (see dmesg)\n1\n0\n")
        self.sim.close()
        self.assertEqual(ext2_state(self.image, self.second), "not clean")

    def test_switching_off(self):
        self.lose_something()
        self.sim.send("poweroff\r")
        self.sim.expect(r"Not all that was written has reached the card\. Going on in 10 seconds\.\n", timeout=60)
        self.sim.expect(r"Power off\.", timeout=30)

    def test_a_program_that_is_still_writing(self):
        self.start(self.image, args=("--card-busy", "60000:700"))
        # more than the cache holds
        said = self.command("dd if=/dev/zero of=/tmp/b bs=1024 count=100 2>/dev/null; "
                            f"cat {'/tmp/b ' * 9}> /mnt/sd/b; echo $?", timeout=170)
        self.assertRegex(said, r"(?m)^cat: write <stdout>: I/O error\n(.*\n)*1\n$")

    @needs("journal")
    def test_a_journal_that_cannot_be_written(self):
        """Nothing more is written then, and the next start puts right what is left."""
        ext2(self.image, self.second, kind="ext4")
        self.start(self.image, args=("--card-busy", "35000:215"))
        said = self.command("for i in 1 2 3 4 5 6 7 8 9; do mkdir /mnt/sd/d$i && echo $i > /mnt/sd/d$i/f; sync; done 2>&1", timeout=90)
        self.assertIn("sd0p2: the journal cannot be kept; the file system is now read-only and needs fsck.ext4\n", said)
        self.assertRegex(said, r"mkdir: .*/mnt/sd/d9: Read-only file system\n")
        self.sim.close()
        self.assertNotIn("needs more than", self.start(self.image))
        # those that a sync had said nothing against
        kept = self.command("cat /mnt/sd/d*/f").split()
        self.assertEqual(kept, [str(i + 1) for i in range(len(kept))])
        self.assertGreater(len(kept), 0)
        self.assertEqual(self.command("mkdir /mnt/sd/later; umount /mnt/sd; echo $?"), "0\n")
        self.sim.close()
        status, text = check_ext2(self.image, self.second)
        self.assertEqual(status, 0, text)
