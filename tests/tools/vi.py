"""Drives vi on a pseudo-terminal and checks the files it writes and what the screen shows.

    python3 tests/tools/vi.py VI [unittest arguments]
"""

import fcntl
import os
import pty
import random
import resource
import shutil
import signal
import stat
import struct
import sys
import tempfile
import termios
import time
import unittest

sys.path[:0] = [os.path.dirname(os.path.abspath(__file__)), os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "sh")]
import edit  # noqa: E402
import pager  # noqa: E402
import vi_and_vim  # noqa: E402

VI = None
ESC = "\x1b"
UP, DOWN, RIGHT, LEFT = "\x1b[A", "\x1b[B", "\x1b[C", "\x1b[D"


class Screen(edit.Screen):
    """As the shell's test has it, with what a screen editor uses besides."""

    def csi(self, params, final):
        numbers = [int(p) if p.isdigit() else 0 for p in params.lstrip("?").split(";")] + [0]
        n = max(numbers[0], 1)
        if params.startswith("?"):
            return
        self.pending = False
        if final == "H":
            self.row, self.col = min(self.rows, n) - 1, min(self.cols, max(numbers[1], 1)) - 1
        elif final == "r":
            self.bottom = (numbers[1] or self.rows) - 1
            self.row = self.col = 0
        elif final in "LM":
            for _ in range(n):
                self.cells.pop(self.bottom if final == "L" else self.row)
                self.cells.insert(self.row if final == "L" else self.bottom, [" "] * self.cols)
        elif final in "JK":
            super().csi(params, final)
        elif final != "m":
            raise ValueError(f"unexpected sequence: {params}{final}")


class Terminal(pager.Terminal):
    def __init__(self, argv, rows, cols, env, cwd):
        self.screen, self.raw, self.status = Screen(rows, cols), b"", None
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(cwd)
            self.set_size(rows, cols, 0)
            os.execve(argv[0], argv, env)

    def set_size(self, rows, cols, fd):
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    def type(self, *keys):
        # Esc and what comes after it are apart, as when they are typed
        for key in keys:
            os.write(self.fd, key.encode())
            self.settle()

    def settle(self):
        """Reads until vi waits for keys, which a write to a slow disk or a command can put off."""
        end = time.monotonic() + 10
        self.read(quiet=0.12)
        while self.busy() and time.monotonic() < end:
            self.read(quiet=0.12)

    def busy(self):
        try:
            with open(f"/proc/{self.pid}/stat") as stat_file, open(f"/proc/{self.pid}/task/{self.pid}/children") as children:
                return stat_file.read().rsplit(")", 1)[1].split()[0] in "RD" or children.read().strip() != ""
        except OSError:
            return False

    @property
    def message(self):
        return self.lines()[-1]

    @property
    def cursor(self):
        return self.screen.row, self.screen.col


class ViTest(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.mkdtemp(prefix="vi-")
        self.addCleanup(shutil.rmtree, self.work, ignore_errors=True)

    def path(self, name):
        return os.path.join(self.work, name)

    def write(self, name, text):
        with open(self.path(name), "wb") as f:
            f.write(text if isinstance(text, bytes) else text.encode())

    def read(self, name):
        with open(self.path(name), "rb") as f:
            return f.read().decode(errors="surrogateescape")

    def start(self, *args, rows=12, cols=40, program=None, **env):
        env = dict({"PATH": os.environ["PATH"], "HOME": self.work, "TERM": "xterm", "LC_ALL": "C.UTF-8"}, **env)
        t = Terminal([program or VI, *args], rows, cols, env, self.work)
        self.addCleanup(t.close)
        t.settle()
        return t

    def assertEnds(self, t, status=0):
        self.assertTrue(t.finished(), t.lines())
        self.assertEqual(t.status, status, t.raw[-2000:])

    def test_a_first_session(self):
        t = self.start("new")
        self.assertEqual(t.lines()[:3], ["", "~", "~"])
        self.assertIn('"new" is a new file', t.message)
        t.type("ihello", "\r", "world", ESC)
        self.assertEqual(t.lines()[:3], ["hello", "world", "~"])
        self.assertEqual(t.cursor, (1, 4))
        self.assertRegex(t.message, r"^new \[\+\] +2/2,5 100%$")
        t.type(":q\r")
        self.assertIn("Changes are not written", t.message)
        t.type("ZZ")
        self.assertEnds(t)
        self.assertEqual(self.read("new"), "hello\nworld\n")
        self.assertEqual(os.listdir(self.work), ["new"])

    def test_saving_keeps_the_file_as_it_was(self):
        self.write("script", "#!/bin/sh\n")
        os.chmod(self.path("script"), 0o751)
        os.symlink("script", self.path("link"))
        t = self.start("link")
        t.type("oexit 0", ESC, ":w\r")
        self.assertIn('"link" 2 lines, 17 bytes written', t.message)
        self.assertTrue(os.path.islink(self.path("link")))
        self.assertEqual(self.read("script"), "#!/bin/sh\nexit 0\n")
        self.assertEqual(stat.S_IMODE(os.stat(self.path("script")).st_mode), 0o751)
        # a file with another name is written where it is, so that both go on being the same
        os.link(self.path("script"), self.path("other"))
        t.type("ggdd", ":w\r", ":q\r")
        self.assertEnds(t)
        self.assertEqual(self.read("other"), "exit 0\n")
        self.assertEqual(sorted(os.listdir(self.work)), ["link", "other", "script"])

    def test_what_is_not_written_over(self):
        self.write("a", "a\n")
        self.write("b", "b\n")
        t = self.start("a")
        t.type(":w b\r")
        self.assertIn("b exists", t.message)
        t.type(":w! b\r")
        self.assertEqual(self.read("b"), "a\n")
        t.type("ox", ESC, ":1w\r")
        self.assertIn("only a part", t.message)
        time.sleep(1.1)
        self.write("a", "from elsewhere\n")
        t.type(":w\r")
        self.assertIn("Changed by another program", t.message)
        t.type(":w >> b\r", ":x!\r")
        self.assertEnds(t)
        self.assertEqual((self.read("a"), self.read("b")), ("a\nx\n", "a\na\nx\n"))

    def test_a_save_that_does_not_fit(self):
        self.write("a", "old\n")
        t = self.start("a")
        # a limit on the size of files stands in for a full card
        self.assertEqual(resource.prlimit(t.pid, resource.RLIMIT_FSIZE, (5000, 5000))[0], resource.RLIM_INFINITY)
        t.type("yy9999p", ":wq\r")
        self.assertIn("Not written: a: File too large", t.message)
        self.assertEqual((self.read("a"), os.listdir(self.work)), ("old\n", ["a"]))
        t.type("u", ":wq\r")
        self.assertEnds(t)
        self.assertEqual(self.read("a"), "old\n")

    def test_read_only(self):
        self.write("a", "one\n")
        os.symlink(VI, self.path("view"))
        for args, program in ((["-R", "a"], None), (["a"], self.path("view"))):
            t = self.start(*args, program=program)
            self.assertIn("[read only]", t.message)
            t.type("x", ":w\r")
            self.assertIn("read only", t.message)
            t.type(":q!\r")
            self.assertEnds(t)
        self.assertEqual(self.read("a"), "one\n")

    def test_files_that_are_not_plain_text(self):
        for name, text, keys, wanted in (("empty", "", ":w\r", ""), ("blank", "\n", ":w\r", "\n"), ("gone", "a\nb\n", "dG:w\r", ""),
                                         ("cut", "a\nb", ":w\r", "a\nb\n"), ("crlf", "a\r\nb\r\n", "x:w\r", "\r\nb\r\n"),
                                         ("bytes", b"\xff\0\xc3x\n\xe9\n", "x:w\r", b"\0\xc3x\n\xe9\n".decode(errors="surrogateescape"))):
            self.write(name, text)
            t = self.start(name)
            if name == "bytes":
                self.assertEqual(t.lines()[:2], ["<ff>^@<c3>x", "<e9>"])
            t.type(keys, ":q\r")
            self.assertEnds(t)
            self.assertEqual(self.read(name), wanted, name)
        t = self.start(self.work)
        self.assertIn("directory", t.message)
        t.type(":q\r")
        self.assertEnds(t)

    def test_long_lines_and_wide_characters(self):
        self.write("a", "x" * 39 + "yz\n\tnaïve 中\x01\n" + "w" * 320 + "\nend\n")
        t = self.start("a")
        self.assertEqual(t.lines()[:4], ["x" * 39 + "y", "z", "        naïve <4e2d>^A", "w" * 40])
        t.type("$")
        self.assertEqual(t.cursor, (1, 0))
        t.type("j")
        self.assertEqual(t.cursor, (2, 20))
        # down a line that has all of the screen, a row at a time where that is needed
        t.type("j$")
        self.assertEqual(t.cursor, (10, 39))
        t.type("j")
        self.assertEqual((t.lines()[9], t.cursor[0]), ("end", 9))
        # typing at the end of a row goes on to the next
        t.type("gg", "$x$x", "A")
        self.assertEqual(t.cursor, (0, 39))
        t.type("Q")
        self.assertEqual((t.cursor, t.lines()[0]), ((1, 0), "x" * 39 + "Q"))

    def test_a_line_that_does_not_fit_and_one_that_is_too_tall(self):
        self.write("a", "one\n" * 8 + "x" * 200 + "\nend\n" + "y" * 1000 + "z\n")
        t = self.start("a")
        self.assertEqual(t.lines()[7:11], ["one", "@", "@", "@"])
        t.type("G$")
        self.assertEqual(t.lines()[10], "z")
        self.assertEqual(t.cursor, (10, 0))
        t.type("0")
        self.assertEqual((t.cursor, t.lines()[10]), ((0, 0), "y" * 40))

    def test_searching(self):
        self.write("a", "".join(f"line {i} of Text\n" for i in range(1, 61)))
        t = self.start("a")
        t.type("/ine 4[25]\r")
        self.assertRegex(t.message, r"42/60,2 ")
        t.type("n")
        self.assertRegex(t.message, r"45/60,2 ")
        t.type("n")
        self.assertIn("Searched past the end", t.message)
        t.type("/text\r")
        self.assertIn("Not found: text", t.message)
        t.type(":set ic\r", "/" + UP + "\r")
        self.assertRegex(t.message, r"42/60,12 ")
        t.type("?line 3?+1\r")
        self.assertRegex(t.message, r"40/60,1 ")
        t.type("/\\(a\r")
        self.assertIn(r"\( without \)", t.message)
        t.type("''")
        self.assertRegex(t.message, r"42/60")

    def test_programs_and_filters(self):
        self.write("a", "pear\napple\nfig\n")
        t = self.start("a")
        t.type("!Gsort\r")
        self.assertEqual(t.lines()[:3], ["apple", "fig", "pear"])
        self.assertIn("3 lines filtered", t.message)
        t.type("u")
        self.assertEqual(t.lines()[0], "pear")
        t.type(":2r !echo hello; exit 3\r")
        self.assertEqual(t.lines()[:4], ["pear", "apple", "hello", "fig"])
        t.type(":$!tr a-z A-Z\r", ":!cat a; false\r")
        self.assertIn("exit status 1", t.text())
        self.assertIn("[Press Enter]", t.text()[-1])
        t.type("\r")
        self.assertEqual(t.lines()[:4], ["pear", "apple", "hello", "FIG"])
        t.type(":w !cat > b\r", "\r", ":w\r", ":e b\r", ":r #\r", ":wq\r")
        self.assertEnds(t)
        self.assertEqual(self.read("b"), "pear\n" + "pear\napple\nhello\nFIG\n" + "apple\nhello\nFIG\n")

    def test_several_files(self):
        for name in "abc":
            self.write(name, name + "\n")
        t = self.start("a", "b", "c")
        t.type("x", ":n\r")
        self.assertIn("not written", t.message)
        t.type(":wn\r", "yy", ":n\r", "p", ":w\r", ":args\r")
        self.assertRegex(t.message, r"^a b \[c\] ")
        t.type(":rew\r", ":q\r")
        self.assertIn("2 more to edit", t.message)
        t.type(":q\r")
        self.assertEnds(t)
        self.assertEqual((self.read("a"), self.read("c")), ("\n", "c\nb\n"))

    def test_settings(self):
        self.write("a", "\tone\ntwo\n")
        self.write(".exrc", '" remarks\nset ts=4 nu\n')
        t = self.start("a", "+/two")
        self.assertEqual(t.lines()[:3], ["  1     one", "  2 two", "~"])
        self.assertEqual(t.cursor, (1, 4))
        t.type(":set nonu list\r")
        self.assertEqual(t.lines()[:2], ["^Ione$", "two$"])
        t.type(":set\r")
        self.assertIn("nonu", t.text()[-3])
        self.assertIn("ts=4", t.text()[-2])
        t.type("\r")
        self.assertEqual(t.lines()[:2], ["^Ione$", "two$"])
        t.type(":set nothing\r")
        self.assertIn("There is no option", t.message)
        t = self.start("-c", "2", "a", EXINIT="set ai et|set sw=2")
        t.type(">>", "ofoo", "\r", ESC, "ibar", ESC, ":wq\r")
        self.assertEnds(t)
        self.assertEqual(self.read("a"), "\tone\n  two\n  foo\nbar\n")
        # what is wrong with the settings is seen before the file is
        t = self.start("a", EXINIT="set wrong")
        self.assertIn("There is no option wrong", t.text()[-2])
        t.type("\r", ":q\r")
        self.assertEnds(t)

    def test_asking_at_each_substitution(self):
        self.write("a", "o o\no\no\no\n")
        t = self.start("a", "-c", "set nu")
        t.type(":%s/o/X/gc\r")
        self.assertIn("Replace this?", t.message)
        t.type("y", "n", "y", "l", ":x\r")
        self.assertEnds(t)
        self.assertEqual(self.read("a"), "X o\nX\nX\no\n")

    def test_undo_when_memory_is_short(self):
        text = "".join(f"line {i}\n" for i in range(1500))
        self.write("a", text)
        t = self.start("a", VI_MEMORY="20000")
        t.type("x", "dG")
        self.assertIn("Delete anyway? (y/n)", t.message)
        t.type("n")
        self.assertIn("Not deleted", t.message)
        t.type("dG", "y", "u")
        self.assertIn("no memory", t.message)
        t.type("ix", ESC, "u", "\x12", ":wq\r")
        self.assertEnds(t)
        self.assertEqual(self.read("a"), "x\n")
        self.write("big", "x" * 30000)
        t = self.start("big", VI_MEMORY="20000")
        self.assertIn("too big: 30 KB", t.message)
        t.type(":w\r")
        self.assertIn("no file name", t.message)
        # as many small changes as it takes to have to forget some
        self.write("a", text[:12000])
        t = self.start("a", VI_MEMORY="20000")
        t.type(":%s/line/a longer line/\r")
        self.assertIn("Not enough memory", t.message)
        t.type("u", ":wq\r")
        self.assertEnds(t)
        self.assertEqual(self.read("a"), text[:12000].rstrip("\n") + "\n")

    def test_a_new_size_and_stopping(self):
        self.write("a", "x" * 30 + "\n" + "two\n" * 30)
        t = self.start("a")
        t.screen = Screen(8, 20)
        t.set_size(8, 20, t.fd)
        t.read()
        self.assertEqual(t.lines()[:3], ["x" * 20, "x" * 10, "two"])
        self.assertRegex(t.message, "31")
        t.type("\x1a")
        pid, status = os.waitpid(t.pid, os.WUNTRACED | os.WNOHANG)
        self.assertTrue(pid and os.WIFSTOPPED(status))
        self.assertTrue(termios.tcgetattr(t.fd)[3] & termios.ICANON)
        os.kill(t.pid, signal.SIGCONT)
        t.read()
        t.type("dd")
        self.assertEqual(t.lines()[0], "two")
        os.kill(t.pid, signal.SIGTERM)
        self.assertTrue(t.finished())
        self.assertTrue(termios.tcgetattr(t.fd)[3] & termios.ICANON)

    def test_the_keys_of_the_arrows(self):
        self.write("a", "one two\nthree\n")
        t = self.start("a")
        t.type(DOWN, "\x1b[F", "a!", UP, "\x1b[1~", ">", RIGHT + RIGHT, "\x1b[3~", ESC, "\x1b[1;2C", "x", ":wq\r")
        self.assertEnds(t)
        self.assertEqual(self.read("a"), ">on wo\nthree!\n")

    def test_the_screen_is_as_if_drawn_afresh(self):
        settings = ["", "set nu", "set list", "set ts=4 sw=4 ai", "set nu ts=3"]
        moves = ["\x06", "\x02", "\x04", "\x15", "\x05", "\x19", "zt", "zb", "z.", "G", "H", "L", "M"]
        for seed in range(12):
            r = random.Random(seed)
            rows, cols = r.choice([(24, 80), (12, 40), (40, 53), (6, 20)])
            text = "".join(vi_and_vim.a_text(r) for _ in range(r.randint(1, 8)))
            self.write("a", text.replace("foo", "foo " * r.randint(5, 60)) if r.random() < 0.4 else text)
            t = self.start("a", rows=rows, cols=cols, EXINIT=r.choice(settings))
            for _ in range(6):
                keys = "".join(vi_and_vim.edit(r, r.choice(["plain", "undo", "ex"])) if r.random() < 0.45 else
                               r.choice([vi_and_vim.motion(r), r.choice(moves)]) for _ in range(r.randint(1, 4)))
                t.type(keys.replace(ESC + "O", ESC + "mzO"))
                drawn = t.lines()[:-1], t.cursor
                t.type("\x0c")
                self.assertEqual(drawn, (t.lines()[:-1], t.cursor), f"seed {seed}, after {keys!r}")
            t.close()
            t.status = 0
            t.fd = os.open("/dev/null", os.O_RDONLY)


if __name__ == "__main__":
    VI = os.path.abspath(sys.argv.pop(1))
    unittest.main()
