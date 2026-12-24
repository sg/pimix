#!/usr/bin/env python3
"""Types at the shell through a pseudo-terminal, to try its line editor, history and Tab completion.

    tests/sh/edit.py SHELL [unittest arguments]

What the shell writes is fed to a model of a VT100's screen, which wraps late as the VT100 did,
so that what someone would see can be compared with what the line holds.
"""

import codecs
import fcntl
import os
import pty
import random
import re
import select
import shutil
import signal
import struct
import sys
import tempfile
import termios
import time
import unittest

SHELL = None

UP, DOWN, RIGHT, LEFT = "\033[A", "\033[B", "\033[C", "\033[D"
HOME, END, DELETE = "\033[1~", "\033[4~", "\033[3~"
ALT_B, ALT_F = "\033b", "\033f"


def ctrl(c):
    return chr(ord(c) & 0x1F)


class Screen:
    def __init__(self, rows, cols):
        self.rows, self.cols = rows, cols
        self.cells = [[" "] * cols for _ in range(rows)]
        self.row = self.col = 0
        self.pending = False
        self.saved = (0, 0, False)
        self.state = ""
        self.decoder = codecs.getincrementaldecoder("utf-8")("replace")

    def line_feed(self):
        if self.row == self.rows - 1:
            self.cells.pop(0)
            self.cells.append([" "] * self.cols)
        else:
            self.row += 1

    def feed(self, data):
        for c in self.decoder.decode(data):
            self.take(c)

    def take(self, c):
        if self.state == "\033":
            self.state = "\033[" if c == "[" else ""
            if c == "7":
                self.saved = (self.row, self.col, self.pending)
            elif c == "8":
                self.row, self.col, self.pending = self.saved
            return
        if self.state.startswith("\033["):
            if " " <= c <= "?":
                self.state += c
                return
            self.csi(self.state[2:], c)
            self.state = ""
            return
        if c == "\033":
            self.state = c
        elif c == "\r":
            self.col, self.pending = 0, False
        elif c == "\n":
            self.line_feed()
            self.pending = False
        elif c == "\b":
            self.col, self.pending = max(0, self.col - 1), False
        elif c >= " " and c != "\x7f":
            if self.pending:
                self.col, self.pending = 0, False
                self.line_feed()
            self.cells[self.row][self.col] = c
            if self.col == self.cols - 1:
                self.pending = True
            else:
                self.col += 1

    def csi(self, params, final):
        numbers = [int(p) if p.isdigit() else 0 for p in params.split(";")]
        n = max(numbers[0], 1)
        self.pending = False
        if final == "A":
            self.row = max(0, self.row - n)
        elif final == "B":
            self.row = min(self.rows - 1, self.row + n)
        elif final == "C":
            self.col = min(self.cols - 1, self.col + n)
        elif final == "D":
            self.col = max(0, self.col - n)
        elif final == "H":
            self.row, self.col = 0, 0
        elif final == "J":
            if numbers[0] == 2:
                self.cells = [[" "] * self.cols for _ in range(self.rows)]
            else:
                self.cells[self.row][self.col:] = [" "] * (self.cols - self.col)
                for r in range(self.row + 1, self.rows):
                    self.cells[r] = [" "] * self.cols
        elif final == "K":
            self.cells[self.row][self.col:] = [" "] * (self.cols - self.col)

    def lines(self):
        return ["".join(r).rstrip() for r in self.cells]


class Shell:
    """The shell, started on a pseudo-terminal of its own."""

    def __init__(self, home, rows=40, cols=80, env=None):
        environment = {
            "HOME": home,
            "PATH": f"{home}/bin:/usr/bin:/bin",
            "TERM": "xterm",
            "PS1": "$ ",
            "PS2": "> ",
        }
        environment.update(env or {})
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            try:
                fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
                os.chdir(home)
                os.execve(SHELL, ["sh"], environment)
            finally:
                os._exit(127)
        self.screen = Screen(rows, cols)
        self.output = b""
        self.status = None
        self.idle()

    def drain(self, wait):
        got = False
        while select.select([self.fd], [], [], wait)[0]:
            try:
                data = os.read(self.fd, 4096)
            except OSError:
                data = b""
            if not data:
                self.finish()
                return got
            self.output += data
            self.screen.feed(data)
            got, wait = True, 0
        return got

    def waiting_for_a_key(self):
        try:
            with open(f"/proc/{self.pid}/syscall") as f:
                call = f.read().split()
        except OSError:
            return False
        # read() from descriptor 0, and not the wait for the rest of a key's sequence
        return call[:2] == ["0", "0x0"]

    def idle(self, timeout=10):
        """Waits for the shell to have dealt with all it was sent, and to wait for more."""
        end = time.monotonic() + timeout
        quiet = 0
        while time.monotonic() < end and self.status is None:
            got = self.drain(0.01)
            quiet = 0 if got or not self.waiting_for_a_key() else quiet + 1
            if quiet >= 3:
                return
        if self.status is None:
            raise AssertionError("the shell did not come back to wait for a key")

    def type(self, keys):
        mark = len(self.output)
        os.write(self.fd, keys.encode() if isinstance(keys, str) else keys)
        self.idle()
        return self.output[mark:].decode(errors="replace")

    def run(self, command):
        """Types a command and Enter, and gives what came after it on the screen, without the next prompt."""
        text = self.type(command + "\r")
        text = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b[78]|\a", "", text).replace("\r", "")
        return text.split("\n", 1)[1].removesuffix("$ ")

    def finish(self):
        if self.status is None:
            _, status = os.waitpid(self.pid, 0)
            self.status = os.waitstatus_to_exitcode(status)

    def close(self):
        if self.status is None:
            os.kill(self.pid, signal.SIGKILL)
            self.finish()
        os.close(self.fd)

    def cursor(self):
        return self.screen.row, self.screen.col, self.screen.pending


class EditTest(unittest.TestCase):
    def setUp(self):
        self.home = tempfile.mkdtemp(prefix="sh-edit-")
        os.mkdir(f"{self.home}/bin")
        self.shells = []

    def tearDown(self):
        for s in self.shells:
            s.close()
        shutil.rmtree(self.home)
        for s in self.shells:
            self.assertNotRegex(s.output.decode(errors="replace"), "runtime error|Sanitizer")

    def start(self, **kw):
        s = Shell(self.home, **kw)
        self.shells.append(s)
        return s

    def history_file(self):
        with open(f"{self.home}/.sh_history") as f:
            return f.read()

    def test_typing_is_written_back_plainly(self):
        sh = self.start()
        # nothing but the characters, so that the screen and a serial terminal see no more than before
        self.assertEqual(sh.type("echo hello"), "echo hello")
        self.assertEqual(sh.type("\r"), "\r\nhello\r\n$ ")

    def test_moving_and_changing_the_line(self):
        sh = self.start()
        self.assertEqual(sh.run("echo wrld" + LEFT * 3 + "o"), "world\n")
        self.assertEqual(sh.run("cho x" + ctrl("A") + "e" + ctrl("E") + "y"), "xy\n")
        self.assertEqual(sh.run("echo abXc" + LEFT * 2 + DELETE + "\x7f" + "b"), "abc\n")
        self.assertEqual(sh.run("echo one two three" + ctrl("W") + ctrl("W") + ctrl("Y") + ctrl("Y")), "one two two\n")
        self.assertEqual(sh.run("echo gone" + ctrl("U") + "echo kept" + ALT_B + ctrl("K") + "back"), "back\n")
        self.assertEqual(sh.run("echo a.b-c" + ALT_B + ALT_B + ctrl("D") + ALT_F + "Z"), "a.-cZ\n")
        # Alt or Shift with Left and Right, as the PicoCalc's keyboard sends them
        self.assertEqual(sh.run("echo ab cd" + "\033" + LEFT + "\033[1;2D" + "X" + "\033[1;2C" + "Y"), "XabY cd\n")
        self.assertEqual(sh.run("echo é" + LEFT + "à"), "àé\n")

    def test_lines_from_the_history(self):
        sh = self.start()
        sh.run("echo first")
        sh.run("echo second")
        self.assertIn("echo second", sh.type(UP))
        self.assertIn("echo first", sh.type(UP))
        self.assertEqual(sh.type(UP), "\a")
        self.assertEqual(sh.run(""), "first\n")
        self.assertEqual(self.history_file(), "echo first\necho second\necho first\n")

        # what is typed is kept while other lines are looked at, and a line from the history that is
        # changed and run is added as a new line, leaving the old one as it was
        sh.type("echo typed")
        sh.type(UP + "\x7f" * 5 + "again" + UP + DOWN)
        self.assertEqual(sh.screen.lines()[sh.screen.row], "$ echo again")
        sh.type(DOWN)
        self.assertEqual(sh.screen.lines()[sh.screen.row], "$ echo typed")
        self.assertEqual(sh.type(DOWN), "\a")
        sh.type(UP)
        self.assertEqual(sh.run(""), "again\n")
        self.assertEqual(sh.run(UP + UP), "first\n")
        self.assertEqual(
            sh.run("history"),
            "    1  echo first\n    2  echo second\n    3  echo first\n    4  echo again\n    5  echo first\n    6  history\n",
        )
        self.assertEqual(sh.run("history 2"), "    6  history\n    7  history 2\n")

        # lines that begin with a space, or repeat the one before, are not kept
        sh.run(" echo secret")
        sh.run("history 1")
        sh.run("history 1")
        self.assertNotIn("secret", self.history_file())
        self.assertTrue(self.history_file().endswith("history 2\nhistory 1\n"))

        self.assertEqual(sh.run("history -c; history"), "")
        self.assertFalse(os.path.exists(f"{self.home}/.sh_history"))
        self.assertEqual(sh.type(UP), "\a")

    def test_the_history_of_shells_before(self):
        with open(f"{self.home}/.sh_history", "w") as f:
            f.write("".join(f"echo {i}\n" for i in range(1, 251)))
        sh = self.start(env={"HISTSIZE": "5"})
        self.assertEqual(sh.run(UP + UP), "249\n")
        self.assertEqual(sh.run("history"), "    1  echo 248\n    2  echo 249\n    3  echo 250\n    4  echo 249\n    5  history\n")
        # the file is cut down when it holds more than twice what is kept
        self.assertEqual(self.history_file(), "echo 246\necho 247\necho 248\necho 249\necho 250\necho 249\nhistory\n")

        sh = self.start(env={"HISTFILE": f"{self.home}/elsewhere"})
        sh.run("echo there")
        with open(f"{self.home}/elsewhere") as f:
            self.assertEqual(f.read(), "echo there\n")
        self.assertEqual(os.stat(f"{self.home}/elsewhere").st_mode & 0o777, 0o600)

    def test_searching_the_history(self):
        sh = self.start()
        for line in ("echo alpha", "echo beta", "echo alphabet"):
            sh.run(line)
        sh.type(ctrl("R") + "alp")
        self.assertEqual(sh.screen.lines()[sh.screen.row], "(reverse-i-search)`alp': echo alphabet")
        sh.type(ctrl("R"))
        self.assertEqual(sh.screen.lines()[sh.screen.row], "(reverse-i-search)`alp': echo alpha")
        self.assertIn("\a", sh.type(ctrl("R")))
        self.assertEqual(sh.screen.lines()[sh.screen.row], "(failed reverse-i-search)`alp': echo alpha")
        self.assertEqual(sh.run(""), "alpha\n")

        # a key other than Enter takes the line found and does what it does
        sh.type(ctrl("R") + "beta" + ctrl("E") + "!")
        self.assertEqual(sh.screen.lines()[sh.screen.row], "$ echo beta!")
        sh.type(ctrl("U") + "echo kept" + ctrl("R") + "alpha" + ctrl("G"))
        self.assertEqual(sh.screen.lines()[sh.screen.row], "$ echo kept")
        self.assertEqual(sh.run(""), "kept\n")

    def test_the_keys_that_end_a_line(self):
        sh = self.start()
        out = sh.type("echo partial" + ctrl("C"))
        self.assertIn("^C", out)
        self.assertNotIn("partial\r\n", sh.output.decode())
        self.assertEqual(sh.run("echo $?"), "130\n")

        # a signal with a trap has it run, and the line is then shown again to go on with
        sh.run("trap 'echo caught' USR1")
        sh.type("echo still")
        os.kill(sh.pid, signal.SIGUSR1)
        sh.idle()
        self.assertEqual(sh.screen.lines()[sh.screen.row - 1 : sh.screen.row + 1], ["caught", "$ echo still"])
        self.assertEqual(sh.run(" here"), "still here\n")

        sh.type("echo x" + LEFT + ctrl("D"))
        self.assertEqual(sh.screen.lines()[sh.screen.row], "$ echo")
        sh.type(ctrl("U") + ctrl("D"))
        self.assertEqual(sh.status, 0)

    def test_without_editing(self):
        sh = self.start()
        self.assertIn("emacs           on", sh.run("set -o"))
        sh.run("set +o emacs")
        self.assertEqual(sh.run("set -o | grep emacs"), "emacs           off\n")
        # the terminal's own line editing is back, so a key's sequence goes in as it is
        self.assertEqual(sh.run("echo x" + LEFT + "y | od -An -c"), "   x 033   [   D   y  \\n\n")
        # only what is typed at the line editor goes in the history
        self.assertEqual(self.history_file(), "set -o\nset +o emacs\n")
        sh = self.start(env={"TERM": "dumb"})
        self.assertEqual(sh.run("echo a" + UP + " | od -An -c"), "   a 033   [   A  \\n\n")

    def make_files(self):
        for name in ("alpha.txt", "alphabet/", "beta file", ".hidden", "many/", "bin/zq_prog", "bin/zq_tool"):
            if name.endswith("/"):
                os.mkdir(f"{self.home}/{name}")
            else:
                open(f"{self.home}/{name}", "w").close()
        for name in ("zq_prog", "zq_tool"):
            os.chmod(f"{self.home}/bin/{name}", 0o755)
        open(f"{self.home}/alphabet/inside", "w").close()
        for i in range(120):
            open(f"{self.home}/many/f{i:03}", "w").close()

    def line(self, sh):
        return sh.screen.lines()[sh.screen.row]

    def test_aliases(self):
        sh = self.start()
        sh.run("alias qqsay='echo said' qqpipe='echo piped |'")
        sh.type("qqs\t")
        self.assertEqual(self.line(sh), "$ qqsay")
        # which also shows that the name was followed by a space
        self.assertEqual(sh.run("one"), "said one\n")
        # what an alias leaves unfinished is asked for on a line of its own
        self.assertEqual(sh.run("qqpipe"), "> ")
        self.assertEqual(sh.run("cat"), "piped\n")
        self.assertEqual(self.history_file(), "alias qqsay='echo said' qqpipe='echo piped |'\nqqsay one\nqqpipe\ncat\n")

    def test_completing_names(self):
        self.make_files()
        sh = self.start(env={"ZEBRA_ONE": "1", "ZEBRA_TWO": "2", "PATH": f"{self.home}/bin"})
        sh.type("ls al")
        self.assertEqual(sh.type("\t"), "pha\a")
        out = sh.type("\t")
        self.assertIn("alpha.txt  alphabet/\r\n$ ls alpha", out)
        sh.type("b\t")
        self.assertEqual(self.line(sh), "$ ls alphabet/")
        sh.type("\t")
        self.assertEqual(self.line(sh), "$ ls alphabet/inside")
        sh.type(ctrl("U") + "cat be\t")
        self.assertEqual(self.line(sh), "$ cat beta\\ file")
        sh.type(ctrl("U") + 'cat "be\t')
        self.assertEqual(self.line(sh), '$ cat "beta file"')
        sh.type(ctrl("U") + "cat .h\t")
        self.assertEqual(self.line(sh), "$ cat .hidden")
        sh.type(ctrl("U") + "zq\t\t")
        self.assertIn("zq_prog  zq_tool", sh.screen.lines()[sh.screen.row - 1])
        sh.type("t\t")
        self.assertEqual(self.line(sh), "$ zq_tool")
        sh.type(ctrl("U") + "hist\t")
        self.assertEqual(self.line(sh), "$ history")
        sh.type(ctrl("U") + "echo x | zq_p\t")
        self.assertEqual(self.line(sh), "$ echo x | zq_prog")
        sh.type(ctrl("U") + "echo x > zq\t")
        self.assertEqual(self.line(sh), "$ echo x > zq")
        sh.type(ctrl("U") + "echo $ZEBRA_O\t")
        self.assertEqual(self.line(sh), "$ echo $ZEBRA_ONE")
        sh.type(ctrl("U") + 'echo "$ZEBRA_T\t')
        self.assertEqual(self.line(sh), '$ echo "$ZEBRA_TWO')
        sh.type(ctrl("U") + "ls ~ro\t")
        self.assertEqual(self.line(sh), "$ ls ~root/")
        sh.type(ctrl("U") + "f() { :; }; f\t")
        self.assertEqual(self.line(sh), "$ f() { :; }; f")
        sh.run("")
        sh.type("fals\t" + ctrl("U") + "f\t\t")
        self.assertEqual(sh.screen.lines()[sh.screen.row - 1].split(), ["f", "false", "fg", "fi", "for"])

        sh.type(ctrl("U") + "ls many/\t\t")
        self.assertEqual(self.line(sh), "Display all 120 possibilities? (y or n)")
        sh.type("n")
        self.assertEqual(self.line(sh), "$ ls many/f")
        sh.type("\t")
        self.assertEqual(self.line(sh), "Display all 120 possibilities? (y or n)")
        sh.type("y")
        self.assertEqual(sh.screen.lines()[sh.screen.row - 1].split(), ["f009", "f019", "f029", "f039", "f049", "f059", "f069", "f079", "f089", "f099", "f109", "f119"])
        self.assertEqual(self.line(sh), "$ ls many/f")
        sh.type(ctrl("U") + "ls nothing")
        self.assertEqual(sh.type("\t"), "\a")

    def check_screen(self, sh, top, prompt, text, pos):
        cols = sh.screen.cols
        whole = prompt + text
        rows = [whole[i : i + cols].rstrip() for i in range(0, max(len(whole), 1), cols)]
        shown = sh.screen.lines()[top : top + len(rows) + 1]
        self.assertEqual(shown, rows + [""], f"text {text!r}")
        at = len(prompt) + pos
        if at == len(whole) and at % cols == 0:
            want = (top + at // cols - 1, cols - 1, True)
        else:
            want = (top + at // cols, at % cols, False)
        self.assertEqual(sh.cursor(), want, f"text {text!r} at {pos}")

    def test_wrapped_lines(self):
        """Random changes to a line that wraps over several rows of a narrow terminal."""
        for cols, seed in ((7, 1), (10, 4), (33, 3)):
            with self.subTest(cols=cols):
                self.change_at_random(cols, seed)
            os.unlink(f"{self.home}/.sh_history")

    def change_at_random(self, cols, seed):
        sh = self.start(cols=cols)
        sh.type(ctrl("L"))
        rng = random.Random(seed)
        text, pos, killed = "", 0, ""

        def word_left(p, blank=False):
            sep = (lambda c: c in " \t") if blank else (lambda c: not (c.isalnum() or c == "_" or ord(c) >= 0x80))
            while p > 0 and sep(text[p - 1]):
                p -= 1
            while p > 0 and not sep(text[p - 1]):
                p -= 1
            return p

        def word_right(p):
            sep = lambda c: not (c.isalnum() or c == "_" or ord(c) >= 0x80)
            while p < len(text) and sep(text[p]):
                p += 1
            while p < len(text) and not sep(text[p]):
                p += 1
            return p

        for step in range(250):
            r = rng.random()
            # the text is kept short enough that the screen is not scrolled
            if (r < 0.4 and len(text) < 100) or len(text) < 3:
                s = "".join(rng.choice("abc é-") for _ in range(rng.randint(1, 12)))
                text, pos, key = text[:pos] + s + text[pos:], pos + len(s), s
            elif r < 0.55:
                n = rng.randint(1, 15)
                key, pos = LEFT * n, max(0, pos - n)
            elif r < 0.65:
                n = rng.randint(1, 15)
                key, pos = RIGHT * n, min(len(text), pos + n)
            elif r < 0.7:
                key, pos = rng.choice([(HOME, 0), (ctrl("A"), 0), (END, len(text)), (ctrl("E"), len(text))])
            elif r < 0.75:
                key, pos = ALT_B, word_left(pos)
            elif r < 0.8:
                key, pos = ALT_F, word_right(pos)
            elif r < 0.85:
                key, text, pos = "\x7f", text[: max(0, pos - 1)] + text[pos:], max(0, pos - 1)
            elif r < 0.9:
                key, text = DELETE, text[:pos] + text[pos + 1 :]
            elif r < 0.93:
                start = word_left(pos, blank=True)
                key, killed, text, pos = ctrl("W"), text[start:pos] or killed, text[:start] + text[pos:], start
            elif r < 0.95:
                key, killed, text = ctrl("K"), text[pos:] or killed, text[:pos]
            elif r < 0.97:
                key, text, pos = ctrl("Y"), text[:pos] + killed + text[pos:], pos + len(killed)
            elif len(text) > 40:
                key, killed, text, pos = ctrl("U"), text[:pos] or killed, text[pos:], 0
            else:
                continue
            sh.type(key)
            self.check_screen(sh, 0, "$ ", text, pos)
        sh.type(ctrl("A") + "#")
        self.check_screen(sh, 0, "$ ", "#" + text, 1)
        sh.type("\r")
        self.assertEqual(self.history_file(), "#" + text + "\n")
        self.assertEqual(sh.cursor()[1:], (2, False))

    def test_a_prompt_of_more_than_one_line(self):
        sh = self.start(cols=10, env={"PS1": "first\n$ "})
        sh.type(ctrl("L") + "echo 0123456789" + LEFT * 9 + "ab")
        self.assertEqual(sh.screen.lines()[:4], ["first", "$ echo 0ab", "123456789", ""])
        sh.type(ctrl("U"))
        self.assertEqual(sh.screen.lines()[:4], ["first", "$ 12345678", "9", ""])
        sh.type(ctrl("R") + "x" + ctrl("G"))
        self.assertEqual(sh.screen.lines()[:4], ["first", "$ 12345678", "9", ""])
        self.assertEqual(sh.cursor(), (1, 2, False))

    def test_backslash_sequences_in_a_prompt(self):
        os.makedirs(os.path.join(self.home, "deep", "$(echo no) \\e"))
        sh = self.start(cols=20, env={"PS1": r"\[\e[1;32m\]\w\033[m \$ "})
        self.assertIn(b"\x1b[1;32m~\x1b[m $ ", sh.output)
        sh.run("cd deep")
        self.assertEqual(self.line(sh), "~/deep $")
        # what the colours are written with takes no room, so the line wraps where it should
        sh.type("echo 0123456789")
        self.assertEqual(sh.screen.lines()[sh.screen.row - 1:sh.screen.row + 1], ["~/deep $ echo 012345", "6789"])
        sh.type(ctrl("U"))
        # a directory's name is shown as it is, not expanded
        sh.run("cd '$(echo no) \\e'; PS1='\\w> '")
        self.assertEqual("".join(sh.screen.lines()[sh.screen.row - 1:sh.screen.row + 1]), "~/deep/$(echo no) \\e>")
        sh.run("cd /; PS1='\\\\w \\w> '")
        self.assertEqual(self.line(sh), "\\w />")
        sh.run("HOME=/us; cd /usr")
        self.assertEqual(self.line(sh), "\\w /usr>")

    def test_a_terminal_left_without_waiting(self):
        """As a program such as ssh leaves it when it is killed: a read ends at once if nothing was typed."""
        program = "import fcntl, os; fcntl.fcntl(0, fcntl.F_SETFL, os.O_RDWR | os.O_NONBLOCK)"
        sh = self.start(cols=200)
        for _ in range(2):
            sh.run(f"{sys.executable} -c '{program}'")
            time.sleep(0.2)
            sh.run("echo $((6 * 7))")
            self.assertEqual(sh.screen.lines()[sh.screen.row - 1], "42")

    def test_a_coloured_prompt_on_a_dumb_terminal(self):
        sh = self.start(env={"PS1": r"\e[1;32m\w\e[m $ ", "TERM": "dumb"})
        self.assertEqual(sh.output, b"~ $ ")


if __name__ == "__main__":
    SHELL = os.path.abspath(sys.argv.pop(1))
    unittest.main()
