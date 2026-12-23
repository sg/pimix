"""Drives more, and man through it, on a pseudo-terminal of 12 rows and 40 columns, and checks
what the screen shows after each key.

    python3 tests/tools/pager.py MORE MAN
"""

import os
import pty
import re
import select
import shutil
import struct
import sys
import tempfile
import termios
import fcntl
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "sh"))
from edit import Screen  # noqa: E402

ROWS, COLS = 12, 40
MORE = MAN = None
DOWN, UP = "\033[B", "\033[A"


class Terminal:
    """A program on a pseudo-terminal of its own, and the screen it draws."""

    def __init__(self, argv, env=None):
        self.screen = Screen(ROWS, COLS)
        self.raw = b""
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
            os.execve(argv[0], argv, env or {"PATH": "/usr/bin:/bin", "TERM": "xterm"})
        self.status = None

    def read(self, quiet=0.3, limit=5):
        """Takes what the program writes until it has been quiet for a moment."""
        end = time.time() + limit
        got = b""
        while time.time() < end:
            ready, _, _ = select.select([self.fd], [], [], quiet)
            if not ready:
                break
            try:
                data = os.read(self.fd, 4096)
            except OSError:
                break
            if not data:
                break
            got += data
        self.raw += got
        self.screen.feed(got)
        return got

    def type(self, keys):
        os.write(self.fd, keys.encode())
        return self.read()

    def lines(self):
        return self.screen.lines()

    def text(self):
        return [line for line in self.lines() if line]

    def finished(self, limit=5):
        end = time.time() + limit
        while time.time() < end:
            pid, status = os.waitpid(self.pid, os.WNOHANG)
            if pid:
                self.status = os.waitstatus_to_exitcode(status)
                return True
            self.read(quiet=0.05, limit=0.1)
        return False

    def close(self):
        if self.status is None:
            try:
                os.kill(self.pid, 9)
                os.waitpid(self.pid, 0)
            except OSError:
                pass
        os.close(self.fd)


class PagerTest(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.mkdtemp(prefix="pager-")
        self.addCleanup(shutil.rmtree, self.work, ignore_errors=True)
        self.numbers = os.path.join(self.work, "numbers")
        with open(self.numbers, "w") as f:
            f.writelines(f"line {i}\n" for i in range(1, 101))

    def start(self, *argv, env=None):
        t = Terminal(list(argv), env)
        self.addCleanup(t.close)
        t.read()
        return t

    def assertTop(self, t, first, prompt="--More--"):
        lines = t.lines()
        self.assertEqual(lines[0], f"line {first}")
        # once all of the text has been read, how far through it the screen is
        self.assertRegex(lines[ROWS - 1], "^" + re.escape(prompt) + r"(\(\d+%\))?$")

    def test_paging(self):
        t = self.start(MORE, self.numbers)
        self.assertEqual(t.lines()[:ROWS - 1], [f"line {i}" for i in range(1, ROWS)])
        self.assertTop(t, 1)
        t.type(" ")
        self.assertTop(t, 12)
        t.type("b")
        self.assertTop(t, 1)
        t.type("\r")
        self.assertTop(t, 2)
        t.type(DOWN + DOWN)
        self.assertTop(t, 4)
        t.type(UP)
        self.assertTop(t, 3)
        t.type("d")
        self.assertTop(t, 8)
        t.type("u")
        self.assertTop(t, 3)
        t.type("G")
        self.assertTop(t, 90, "(END)")
        t.type("g")
        self.assertTop(t, 1)
        t.type("q")
        self.assertTrue(t.finished())
        self.assertEqual(t.status, 0)
        # the prompt is taken away and the text left
        self.assertEqual(t.lines()[ROWS - 1], "")
        self.assertEqual(t.lines()[0], "line 1")

    def test_searching(self):
        t = self.start(MORE, self.numbers)
        t.type("/line 5\r")
        self.assertTop(t, 5)
        t.type("n")
        self.assertTop(t, 50)
        t.type("N")
        self.assertTop(t, 5)
        t.type("/LINE 7\r")
        self.assertEqual(t.lines()[ROWS - 1], "Not found")
        t.type("/line 7\r")
        self.assertTop(t, 7)
        t.type("/(\r")
        self.assertEqual(t.lines()[ROWS - 1], "Not a regular expression")
        t.type("q")
        self.assertTop(t, 7)
        t.type("q")
        self.assertTrue(t.finished())

    def test_space_at_the_end_quits(self):
        t = self.start(MORE, self.numbers)
        t.type("G")
        self.assertTop(t, 90, "(END)")
        t.type(" ")
        self.assertTrue(t.finished())

    def test_what_fits_is_written_out(self):
        short = os.path.join(self.work, "short")
        with open(short, "w") as f:
            f.write("one\ntwo\n")
        t = self.start(MORE, short)
        self.assertTrue(t.finished())
        self.assertEqual(t.text(), ["one", "two"])

    def test_wide_lines_and_escapes(self):
        wide = os.path.join(self.work, "wide")
        with open(wide, "w") as f:
            f.write("\033[1mbold\033[0m \033[2Jx" + "y" * 80 + "\n" + "".join(f"after {i}\n" for i in range(20)))
        t = self.start(MORE, wide)
        self.assertEqual(t.lines()[:4], ["bold x" + "y" * 34, "y" * 40, "yyyyyy", "after 0"])
        # the bold is kept and the clearing of the screen left out
        self.assertIn(b"\033[1mbold", t.raw)
        self.assertNotIn(b"\033[2J", t.raw)
        t.type("q")

    def test_several_files(self):
        t = self.start(MORE, self.numbers, self.numbers)
        self.assertEqual(t.lines()[:4], ["::::::::::::::", self.numbers, "::::::::::::::", "line 1"])
        t.type("q")

    def test_a_long_text(self):
        # more lines than there is room to keep the places of, so that some are found from others
        long = os.path.join(self.work, "long")
        with open(long, "w") as f:
            f.writelines(f"line {i}\n" for i in range(1, 9001))
        for argv in ([MORE, long], ["/bin/sh", "-c", f"cat {long} | {MORE}"], ["/bin/sh", "-c", f"{MORE} < {long}"]):
            with self.subTest(argv=argv):
                t = self.start(*argv)
                t.type("G")
                self.assertTop(t, 8990, "(END)")
                for first in (8979, 8968, 8957):
                    t.type("b")
                    self.assertTop(t, first)
                t.type(UP)
                self.assertTop(t, 8956)
                t.type("/line 8\r")
                self.assertTop(t, 8957)
                t.type("g/line 4321\r")
                self.assertTop(t, 4321)
                t.type("b")
                self.assertTop(t, 4310)
                self.assertEqual(t.lines()[:ROWS - 1], [f"line {i}" for i in range(4310, 4321)])
                t.type("q")
                self.assertTrue(t.finished())

    def test_a_pipe_that_has_not_ended(self):
        # what has come is shown, and the rest as it comes; the copy leaves nothing behind
        fifo = os.path.join(self.work, "fifo")
        os.mkfifo(fifo)
        env = {"PATH": "/usr/bin:/bin", "TERM": "xterm", "TMPDIR": self.work}
        t = Terminal([MORE, fifo], env)
        self.addCleanup(t.close)
        with open(fifo, "w") as f:
            f.writelines(f"line {i}\n" for i in range(1, 21))
            f.flush()
            t.read()
            self.assertTop(t, 1)
            self.assertEqual(sorted(os.listdir(self.work)), ["fifo", "numbers"])
            f.writelines(f"line {i}\n" for i in range(21, 41))
            f.write("the end, with no newline")
        t.type("  ")
        self.assertTop(t, 23)
        t.type("G")
        self.assertEqual(t.lines()[ROWS - 2:], ["the end, with no newline", "(END)"])
        t.type("q")
        self.assertTrue(t.finished())

    def test_what_cannot_be_read(self):
        t = self.start(MORE, self.work, os.path.join(self.work, "none"), self.numbers)
        said = "".join(t.lines()).replace(" ", "")
        self.assertIn(f"more:{self.work}:Isadirectory", said)
        self.assertIn("/none:Nosuchfileordirectory", said)
        t.type("G")
        self.assertTop(t, 90, "(END)")
        t.type("q")
        # with nowhere to keep a copy the text is shown without stopping
        t = self.start("/bin/sh", "-c", f"cat {self.numbers} | TMPDIR=/nowhere {MORE}")
        self.assertTrue(t.finished())
        self.assertEqual(t.lines()[ROWS - 2], "line 100")
        self.assertIn(b"more: /nowhere: No such file or directory", t.raw)

    def test_man_through_more(self):
        pages = os.path.join(self.work, "man", "man1")
        os.makedirs(pages)
        with open(os.path.join(pages, "alpha.1"), "w") as f:
            f.write(".Dd x\n.Dt ALPHA 1\n.Os\n.Sh NAME\n.Nm alpha\n.Nd the first letter\n.Sh DESCRIPTION\n")
            f.write("".join(f"Line {i} of the text.\n.Pp\n" for i in range(30)))
        bin_dir = os.path.join(self.work, "bin")
        os.makedirs(bin_dir)
        os.symlink(MORE, os.path.join(bin_dir, "more"))
        env = {"PATH": f"{bin_dir}:/usr/bin:/bin", "TERM": "xterm", "MANPATH": os.path.join(self.work, "man")}
        t = self.start(MAN, "alpha", env=env)
        lines = t.lines()
        self.assertEqual(lines[0], "ALPHA(1)                       ALPHA(1)")
        self.assertEqual(lines[2], "NAME")
        self.assertEqual(lines[ROWS - 1], "--More--")
        self.assertTrue(all(len(line) < COLS for line in lines))
        self.assertIn(b"\033[1mNAME", t.raw)
        t.type("q")
        self.assertTrue(t.finished())
        self.assertEqual(t.status, 0)
        # the page shown from its end, once it is known that another was not found
        t = self.start(MAN, "alpha", "none", env=env)
        t.type("G")
        self.assertEqual(t.lines()[ROWS - 1], "(END)")
        t.type("q")
        self.assertTrue(t.finished())
        self.assertEqual(t.status, 1)
        # a pager of the user's own; and none, if there is nowhere to put the page for it
        t = self.start(MAN, "alpha", env={**env, "PAGER": "head -n 3 | tr a-z A-Z"})
        self.assertTrue(t.finished())
        self.assertEqual(t.text(), ["ALPHA(1)                       ALPHA(1)", "NAME"])
        t = self.start(MAN, "alpha", env={**env, "TMPDIR": "/nowhere"})
        self.assertTrue(t.finished())
        self.assertIn(b"man: /nowhere: No such file or directory", t.raw)
        self.assertIn(b"Line 29 of the text.", t.raw)


if __name__ == "__main__":
    MORE = os.path.abspath(sys.argv.pop(1))
    MAN = os.path.abspath(sys.argv.pop(1))
    unittest.main()
