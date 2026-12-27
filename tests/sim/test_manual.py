"""The manual pages that ./build.sh card lays out in build/card, shown by man through more, at
the serial terminal and on the PicoCalc's own screen."""

import os
import re
import shutil
import tempfile
import unittest

import cards
from board import BUILD
from simulator import REPO, UF2, Simulator

TREE = os.path.join(BUILD, "card", "mnt", "sd")
SAMPLES = os.path.join(REPO, "tests", "tools", "man")
PAGES = os.path.join(TREE, "usr", "share", "man")
SERIAL_PROMPT = r"(?m)^/\S* # $"
SCREEN_PROMPT = r"(?m)^/\S* #$"


@unittest.skipUnless(os.path.isdir(PAGES), "build/card has no manual pages; run ./build.sh card")
class ManualTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.mkdtemp(prefix="pimix-man-")
        tree = os.path.join(cls.work, "tree")
        shutil.copytree(os.path.join(TREE, "usr", "share"), os.path.join(tree, "usr", "share"))
        os.makedirs(os.path.join(tree, "home"))
        shutil.copy(os.path.join(SAMPLES, "old.1"), os.path.join(tree, "home"))
        os.makedirs(os.path.join(tree, "var"))
        cls.card = os.path.join(cls.work, "card.img")
        _, second = cards.partitioned(cls.card, megabytes=64, first_megabytes=40)
        cards.ext2(cls.card, second, tree)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.work, ignore_errors=True)

    def start(self, keyboard=False):
        sim = Simulator(UF2, card=self.card, terminal=True, keyboard=keyboard, args=("--fast",))
        self.addCleanup(sim.close)
        sim.expect(SERIAL_PROMPT, timeout=30)
        return sim

    def command(self, sim, line, timeout=30):
        sim.send(line + "\r")
        return sim.expect("(?m)" + re.escape(line) + r"\n((?s:.*?))^/\S* # $", timeout=timeout).group(1)

    def test_finding_pages(self):
        sim = self.start()
        self.assertEqual(self.command(sim, "man -w ls"), "/usr/share/man/man1/ls.1\n")
        # a page for more than one program, found by the names in it
        self.assertEqual(self.command(sim, "man -w halt"), "/usr/share/man/man8/reboot.8\n")
        self.assertEqual(self.command(sim, "man -w mkfs.ext4"), "/usr/share/man/man8/mkfs.ext2.8\n")
        self.assertIn("man(1) - show the manual pages\n", self.command(sim, "man -k manual"))
        self.assertEqual(self.command(sim, "man nosuch; echo $?"), "man: no page for nosuch\n1\n")
        # every page there is formats with nothing it cannot make out
        self.assertEqual(self.command(sim, "for f in /usr/share/man/man*/*; do man -W -l $f > /dev/null; done 2>&1",
                                      timeout=600), "")

    def test_a_page_in_the_older_language(self):
        sim = self.start()
        with open(os.path.join(SAMPLES, "old.txt")) as f:
            wanted = f.read()
        self.assertEqual(self.command(sim, "COLUMNS=53 man -W -l /home/old.1 2>&1 | cat"), wanted)

    def test_a_page_through_a_pipe(self):
        sim = self.start()
        self.assertEqual(self.command(sim, "man ls | head -3"),
                         "LS(1)" + " " * 22 + "General Commands Manual" + " " * 23 + "LS(1)\n\nNAME\n")

    def test_paging_at_the_serial_terminal(self):
        sim = self.start()
        sim.send("man sh\r")
        sim.expect(r"--More--")
        sim.send(" ")
        sim.expect(r"--More--")
        sim.send("/alias\r")
        sim.expect(r"--More--")
        sim.send("q")
        # more takes its prompt off the line, and the shell's prompt is written there
        sim.expect(r"\x1b\[K/\S* # $")
        self.assertEqual(self.command(sim, "echo $?"), "0\n")

    def read_to_the_end(self, sim, line):
        sim.send(line + "\r")
        sim.expect(r"--More--", timeout=30)
        sim.send("G")
        sim.expect(r"\(END\)")
        sim.send("q")
        sim.expect(r"\x1b\[K/\S* # $")

    def test_with_other_programs_running(self):
        sim = self.start()
        self.command(sim, "telnetd & httpd & sleep 1")
        sim.send("sh -l\r")
        sim.expect(r"(?m)sh -l\n(?s:.*?)^/\S* # $")
        # the servers, and as many shells as there are with one more logged in
        self.assertEqual(self.command(sim, "ps | grep -c -E ' (telnetd|httpd)$'"), "2\n")
        self.read_to_the_end(sim, "man sh")
        self.read_to_the_end(sim, "cat /usr/share/man/man1/*.1 | more")
        # the file that the page was in is gone, with what it took
        self.assertEqual(self.command(sim, "ls /tmp"), "")

    def test_with_files_in_memory(self):
        # where /tmp is on /dev/ram0 it can be given up, and is then in the memory for programs
        sim = self.start()
        self.command(sim, "umount /tmp 2> /dev/null")
        free = self.command(sim, "grep MemFree /proc/meminfo; grep MemFree /proc/meminfo")
        self.read_to_the_end(sim, "man sh")
        self.assertEqual(self.command(sim, "ls /tmp; grep MemFree /proc/meminfo; grep MemFree /proc/meminfo"), free)

    def test_paging_on_the_screen(self):
        sim = self.start(keyboard=True)
        sim.type("man man\n")
        screen = sim.expect_screen(r"--More--")
        rows = screen.lines
        # formatted to the 53 columns of the screen, with one to spare
        self.assertEqual(rows[0], "MAN(1)        General Commands Manual         MAN(1)")
        self.assertTrue(all(len(row) <= 52 for row in rows))
        self.assertTrue(rows[-1].startswith("--More--"))
        sim.type(" ")
        sim.expect_screen(r"(?m)^ENVIRONMENT$")
        sim.type("G")
        sim.expect_screen(r"(?m)^SEE ALSO\n +more\(1\), stty\(1\)\n\nPimix +December 22, 2026 +MAN\(1\)\n\(END\)$")
        sim.type("q")
        sim.expect_screen(SCREEN_PROMPT)


if __name__ == "__main__":
    unittest.main()
