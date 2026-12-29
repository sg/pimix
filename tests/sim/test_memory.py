"""How programs share the memory there is: what they say when it runs out, what they do with less
than they would like, and that it is all in one piece again afterwards."""

import os
import re
import shutil
import tempfile
import unittest

from board import BOARD
from cards import ext2, partitioned
from simulator import Simulator

PROMPT = r"^/root # $"
# Enough programs one after another, of different sizes and some of them at the same time, for
# memory that is not given back, or is left in pieces, to show. PIMIX_CHURN asks for more.
ROUNDS = int(os.environ.get("PIMIX_CHURN", 40))


class MemoryTest(unittest.TestCase):
    def setUp(self):
        self.sim = Simulator(terminal=True)
        self.addCleanup(self.sim.close)
        self.sim.expect("(?m)" + PROMPT, timeout=20)

    def command(self, text, timeout=60):
        self.sim.send(text + "\r")
        return self.sim.expect("(?m)" + re.escape(text) + r"\n((?s:.*?))" + PROMPT, timeout=timeout).group(1)

    def largest(self):
        return int(re.search(r"MemLargest: (\d+)", self.command("cat /proc/meminfo")).group(1))

    def test_a_directory_of_many_files(self):
        directory = tempfile.mkdtemp(prefix="pimix-memory-")
        self.addCleanup(shutil.rmtree, directory)
        image, tree = os.path.join(directory, "card.img"), os.path.join(directory, "tree")
        os.makedirs(os.path.join(tree, "d"))
        for i in range(300):
            with open(os.path.join(tree, "d", f"file{i}"), "w"):
                pass
        ext2(image, partitioned(image)[1], tree)
        self.sim.close()
        self.sim = Simulator(terminal=True, card=image)
        self.addCleanup(self.sim.close)
        self.sim.expect("(?m)" + PROMPT, timeout=20)
        self.assertEqual(self.command("ls /mnt/sd/d | wc -l; ls -l /mnt/sd/d | sort | wc -l; ls -lR /mnt/sd/d | wc -l"),
                         "300\n300\n300\n")

    def test_starting_and_ending_programs(self):
        self.command("free")
        before = self.largest()
        self.command("cd /tmp; i=0; while [ $i -lt %d ]; do i=$((i+1)); ls -l /bin | sort | tail -n 1 > a; sleep 1 & "
                     "echo $i > b$((i%%5)); cat a b? | grep -c . > c; sed s/a/b/ a | cat > d; (echo $i) | wc > e; "
                     "wait; done; rm a b? c d e; cd" % ROUNDS, timeout=60 + 3 * ROUNDS)
        self.assertEqual(self.largest(), before)
        self.assertEqual(self.command("ps | grep -c -e sleep -e cat"), "0\n")

    @unittest.skipUnless(BOARD.memory < 1024, "every program has all it asks for")
    def test_room_is_left_beside_a_large_program(self):
        # over a range of what is free, some of which kilo would take to the last page
        self.command("umount /tmp")
        for kb in range(56, 112, 8):
            with self.subTest(kb=kb):
                self.command(f"dd if=/dev/zero of=/tmp/fill bs=1024 count={self.largest() - kb} 2> /dev/null")
                said = self.command("kilo /etc/motd & sleep 1; tail -n 1 /etc/hostname; kill -9 $!; wait")
                self.assertIn("pimix\n", said)
                self.assertNotIn("Not enough memory", said)
                # which has its settings and screen beside the text, so that a little room still is of use
                said = self.command("vi -c 's/^/x/' -c wq /tmp/small > /dev/null; cat /tmp/small; rm /tmp/small")
                self.assertIn("x\n", said)
                self.command("rm /tmp/fill")

    def test_too_little_memory(self):
        before = self.largest()
        # cat is as small as programs are, so it leaves the least for others when it ends
        self.assertEqual(self.command("cat /dev/zero > /full"), "cat: write <stdout>: No space left on device\n")
        refused = self.command("man sh")
        said = re.match(r"-sh: man: Not enough memory: it takes (\d+) KB, and (\d+) KB is free in one piece\n$", refused)
        self.assertTrue(said, refused)
        self.assertGreater(int(said[1]), int(said[2]))
        # where memory is small ls would like more than is free now, and makes do with that
        if BOARD.memory < 1024:
            self.assertEqual(self.command("ls -d /full | cat"), "/full\n")
        self.command("rm /full")
        self.assertEqual(self.largest(), before)

    @unittest.skipUnless(BOARD.serial_waits, "every terminal has a shell from the start")
    def test_terminals_that_wait(self):
        self.sim.close()
        self.sim = Simulator(terminal=True, keyboard=True)
        self.addCleanup(self.sim.close)
        self.sim.expect("(?m)" + PROMPT, timeout=20)
        shells = "ps | grep -c ' sh$'"
        self.assertEqual(self.command(shells), "2\n")
        self.sim.key("alt+f3")
        self.sim.expect_screen(r"\AWelcome to Pimix\.\n/root #$")
        self.assertEqual(self.command(shells), "3\n")
        self.assertRegex(self.command("ps"), r"(?m)^root +1 .* S +- .* init$(?s:.*)^root .* S +tty2 .* sh$")
        # the memory comes back when the shell ends, until someone asks for another
        self.sim.type("exit\n")
        self.sim.expect_screen(r"(?m)^Press Enter for a shell\.$")
        self.assertEqual(self.command(shells), "2\n")
        self.sim.type("\n")
        self.sim.expect_screen(r"(?m)^Press Enter(?s:.*)^Welcome to Pimix\.\n/root #$")
        self.assertEqual(self.command(shells), "3\n")


if __name__ == "__main__":
    unittest.main()
