"""Drives irc on a pseudo-terminal of 12 rows and 40 columns, against a server that says what the
test wants it to, and checks what the screen shows.

    python3 tests/tools/irc.py IRC
"""

import os
import random
import shutil
import signal
import socket
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pager  # noqa: E402
from pager import Terminal  # noqa: E402

ROWS, COLS = pager.ROWS, pager.COLS
IRC = None
NEXT, PREVIOUS = "\x0e", "\x10"
PAGE_UP, PAGE_DOWN = "\033[5~", "\033[6~"

# Stands in for tls and nc: the same arguments and pipes, without encryption.
LINK = """#!/usr/bin/env python3
import os, select, socket, sys
args = [a for a in sys.argv[1:] if a != "-k"]
open(os.path.join(os.path.dirname(sys.argv[0]), "ran"), "a").write(" ".join([os.path.basename(sys.argv[0])] + sys.argv[1:]) + "\\n")
try:
    s = socket.create_connection((args[0], int(args[1])))
except OSError as e:
    sys.exit(f"tls: {args[0]}: {e.strerror}")
while True:
    for f in select.select([0, s], [], [])[0]:
        data = os.read(0, 4096) if f == 0 else s.recv(4096)
        if not data:
            sys.exit(0)
        if f == 0:
            s.sendall(data)
        else:
            os.write(1, data)
"""


class Screen(pager.Screen):
    """The screen, with the cursor put anywhere and a region that scrolls."""

    def __init__(self, rows, cols):
        super().__init__(rows, cols)
        self.top, self.bottom = 0, rows - 1

    def line_feed(self):
        if self.row == self.bottom:
            self.cells.pop(self.top)
            self.cells.insert(self.bottom, [" "] * self.cols)
        elif self.row < self.rows - 1:
            self.row += 1

    def csi(self, params, final):
        numbers = [int(p) if p.isdigit() else 0 for p in params.split(";")]
        if final == "H" and len(numbers) == 2:
            self.row, self.col = numbers[0] - 1, numbers[1] - 1
            self.pending = False
            assert 0 <= self.row < self.rows and 0 <= self.col < self.cols, params
        elif final == "r":
            self.top, self.bottom = (numbers[0] - 1, numbers[1] - 1) if len(numbers) == 2 else (0, self.rows - 1)
            self.row = self.col = 0
        else:
            super().csi(params, final)


class IrcTest(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.mkdtemp(prefix="irc-")
        self.addCleanup(shutil.rmtree, self.work, ignore_errors=True)
        for name in ("tls", "nc"):
            with open(os.path.join(self.work, name), "w") as f:
                f.write(LINK)
            os.chmod(os.path.join(self.work, name), 0o755)
        self.server = socket.create_server(("127.0.0.1", 0))
        self.addCleanup(self.server.close)
        self.server.settimeout(10)
        self.port = self.server.getsockname()[1]

    def start(self, *args, env=None):
        self.t = Terminal([IRC, *args], {"PATH": f"{self.work}:/usr/bin:/bin", "TERM": "xterm", "TZ": "UTC", **(env or {})})
        self.t.screen = Screen(ROWS, COLS)
        self.addCleanup(self.t.close)

    def accept(self):
        self.link, _ = self.server.accept()
        self.addCleanup(self.link.close)
        self.link.settimeout(10)
        self.lines = self.link.makefile("rb")

    def heard(self):
        return self.lines.readline().decode().rstrip("\r\n")

    def say(self, *lines):
        for line in lines:
            self.link.sendall(line.encode() if isinstance(line, str) else line)
            self.link.sendall(b"\r\n")
        self.t.read()

    def begin(self, *channels):
        """Connects as ann, and is let in to the channels."""
        self.start("-n", "ann", f"127.0.0.1:{self.port}", *channels)
        self.accept()
        self.assertEqual(self.heard(), "NICK ann")
        self.assertEqual(self.heard(), "USER ann 0 * :ann")
        self.say(":srv 001 ann :Welcome")
        for channel in channels:
            self.assertEqual(self.heard(), f"JOIN #{channel}")
            self.say(f":ann!a@h JOIN #{channel}")

    def shown(self):
        """What is in the window, without the times."""
        return [line[6:] if line[2:3] == ":" else line for line in self.t.lines()[1:ROWS - 2] if line]

    def bar(self):
        return self.t.lines()[ROWS - 2]

    def test_talking(self):
        self.begin("pico")
        self.assertEqual(self.t.lines()[0], " #pico")
        self.assertEqual(self.bar(), " 1:server  2:#pico")
        self.say(":srv 332 ann #pico :All about it", ":srv 353 ann = #pico :ann @bob carol", ":srv 366 ann #pico :End")
        self.assertEqual(self.t.lines()[0], " #pico  All about it")
        self.assertEqual(self.shown(), ["You are in #pico", "Topic: All about it", "3 people are here"])
        self.t.type("hello\r")
        self.assertEqual(self.heard(), "PRIVMSG #pico :hello")
        self.say(":bob!b@h PRIVMSG #pico :hi ann", ":bob!b@h PRIVMSG #pico :\x01ACTION waves\x01")
        self.assertEqual(self.shown()[3:], ["<ann> hello", "<bob> hi ann", "* bob waves"])
        self.t.type("/me nods\r")
        self.assertEqual(self.heard(), "PRIVMSG #pico :\x01ACTION nods\x01")
        self.t.type("//etc\r")
        self.assertEqual(self.heard(), "PRIVMSG #pico :/etc")
        self.say("PING :xyz")
        self.assertEqual(self.heard(), "PONG :xyz")
        # those who have said nothing come and go without a word
        self.say(":carol!c@h PART #pico", ":bob!b@h QUIT :bye")
        self.assertEqual(self.shown()[-2:], ["<ann> /etc", "bob has left IRC (bye)"])
        self.t.type("/quit so long\r")
        self.assertEqual(self.heard(), "QUIT :so long")
        self.link.shutdown(socket.SHUT_RDWR)
        self.assertTrue(self.t.finished())
        self.assertEqual(self.t.status, 0)
        with open(os.path.join(self.work, "ran")) as f:
            self.assertEqual(f.read(), f"tls 127.0.0.1 {self.port}\n")

    def test_wrapping(self):
        self.begin("pico")
        self.say(":bob!b@h PRIVMSG #pico :" + "word " * 12 + "end")
        self.assertEqual(self.shown()[1:], ["<bob> word word word word word", "      word word word word word word word",
                                            "      end"])
        # rows that are full to the last column, of characters of two bytes, keep all of them
        self.say(":bob!b@h PRIVMSG #pico :" + "\u00e9" * 70)
        self.assertEqual(self.shown()[4:], ["<bob> " + "\u00e9" * 28, "      " + "\u00e9" * 34, "      " + "\u00e9" * 8])
        self.assertEqual(self.bar(), " 1:server  2:#pico")

    def test_windows(self):
        self.begin("one", "two")
        self.assertEqual(self.bar(), " 1:server  2:#one  3:#two")
        self.say(":bob!b@h PRIVMSG #one :first")
        self.assertEqual(self.bar(), " 1:server  2:#one+  3:#two")
        self.say(":bob!b@h PRIVMSG #one :Ann: second", ":bob!b@h PRIVMSG #one :annex")
        self.assertEqual(self.bar(), " 1:server  2:#one!  3:#two")
        self.t.type(PREVIOUS)
        self.assertEqual(self.bar(), " 1:server  2:#one  3:#two")
        self.assertEqual(self.shown(), ["You are in #one", "<bob> first", "<bob> Ann: second", "<bob> annex"])
        self.say(":dan!d@h PRIVMSG ann :psst")
        self.assertEqual(self.bar(), " 1:server  2:#one  3:#two  4:dan!")
        self.t.type("\0334")
        self.assertEqual(self.shown(), ["<dan> psst"])
        self.t.type("what\r")
        self.assertEqual(self.heard(), "PRIVMSG dan :what")
        self.t.type("/part\r")
        self.assertEqual(self.bar(), " 1:server  2:#one  3:#two")
        self.t.type("/part\r")
        self.assertEqual(self.heard(), "PART #two")
        self.say(":ann!a@h PART #two")
        self.assertEqual(self.bar(), " 1:server  2:#one")
        self.t.type(NEXT)
        self.t.type("hello\r")
        self.assertIn("Nobody hears you here", " ".join(self.shown()))
        # more than the bar has room for
        for i in range(20):
            self.say(f":p{i}!p@h PRIVMSG ann :hello")
        self.assertIn("too many windows", " ".join(self.shown()))
        for _ in range(20):
            self.t.type(NEXT)
            number = self.t.lines()[0].split()[0]
            self.assertIn(":server" if number == "127.0.0.1" else f":{number}", self.bar())

    def test_scrolling(self):
        self.begin("pico")
        for i in range(30):
            self.say(f":bob!b@h PRIVMSG #pico :line {i}")
        self.assertEqual(self.shown(), [f"<bob> line {i}" for i in range(21, 30)])
        self.t.type(PAGE_UP)
        self.assertEqual(self.shown(), [f"<bob> line {i}" for i in range(14, 23)])
        self.assertTrue(self.bar().endswith("more below"))
        self.say(":bob!b@h PRIVMSG #pico :line 30")
        self.assertEqual(self.shown(), [f"<bob> line {i}" for i in range(14, 23)])
        for _ in range(9):
            self.t.type(PAGE_UP)
        self.assertEqual(self.shown(), ["You are in #pico"] + [f"<bob> line {i}" for i in range(8)])
        for _ in range(9):
            self.t.type(PAGE_DOWN)
        self.assertEqual(self.shown(), [f"<bob> line {i}" for i in range(22, 31)])
        self.assertEqual(self.bar(), " 1:server  2:#pico")

    def test_typing(self):
        self.begin("pico")
        self.say(":bobby!b@h PRIVMSG #pico :a", ":bob!b@h PRIVMSG #pico :b", ":carol!c@h PRIVMSG #pico :c")
        self.t.type("bo\t")
        self.assertEqual(self.t.lines()[-1], "> bob:")
        self.t.type("\t")
        self.assertEqual(self.t.lines()[-1], "> bobby:")
        self.t.type("\x15ask ca\tnow\x17\x17\x17see\x01I \x05\u00e9\u00e8\x7f\r")
        self.assertEqual(self.heard(), "PRIVMSG #pico :I see\u00e9")
        self.t.type(pager.UP)
        self.assertEqual(self.t.lines()[-1], "> I see\u00e9")
        self.t.type("\x15" + "0123456789" * 9)
        self.assertEqual(self.t.lines()[-1][:1], "<")
        self.assertEqual(self.t.lines()[-1][-3:], "789")
        self.t.type("\x01")
        self.assertEqual(self.t.lines()[-1], "> " + ("0123456789" * 9)[:COLS - 2])
        self.t.type("\x15\x0b" + "x" * 500 + "\r")
        self.assertEqual(len(self.heard()), len("PRIVMSG #pico :") + 400)

    def test_what_others_send(self):
        """Nothing from outside may act on the terminal or go out of bounds."""
        self.begin("pico")
        self.say(":bob!b@h PRIVMSG #pico :\x0304,01red\x03 \x02bold\x02 \x1b[2J\x07\x9b2J")
        self.assertEqual(self.shown()[1:], ["<bob> red bold [2J2J"])
        self.say(b":bob!b@h PRIVMSG #pico :caf\xe9 \xff\xc3")
        self.assertEqual(self.shown()[2:], ["<bob> caf? ??"])
        self.say(":x", ":", " ", "PRIVMSG", "PRIVMSG #pico", ":bob PRIVMSG #pico :", "001", "332 a", "353 a = #pico", ":a!b JOIN",
                 "KICK #pico", ":b NICK", ":srv 433", ":bob!b@h PRIVMSG #pico :\x01", ":bob!b@h PRIVMSG #pico :\x01VERSION\x01",
                 "NICK " + "n" * 300, ":" + "m" * 300 + "!a@b PRIVMSG ann :" + "y" * 600, "TOPIC #pico :" + "\u00e9" * 300,
                 "x " * 400, "z" * 5000, " ".join(f"p{i}" for i in range(40)))
        for _ in range(3):
            self.t.type(NEXT)
            self.t.type(PAGE_UP)
        self.link.sendall(random.Random(1).randbytes(100000).replace(b"\n", b"\n:a PRIVMSG #pico :") + b"\n")
        self.t.read()
        self.assertIsNone(self.t.status)
        self.assertNotIn(b"AddressSanitizer", self.t.raw)
        self.say("PING :still")
        lines = [self.heard()]
        while lines[-1] != "PONG :still":
            lines.append(self.heard())

    def test_connecting_again(self):
        self.begin("pico")
        self.link.shutdown(socket.SHUT_RDWR)
        self.t.read()
        self.assertIn("trying again in 10 seconds", " ".join(" ".join(self.shown()).split()))
        self.t.type("/connect\r")
        self.accept()
        self.assertEqual(self.heard(), "NICK ann")
        self.assertEqual(self.heard(), "USER ann 0 * :ann")
        self.say(":srv 433 * ann :Nickname is already in use")
        self.assertEqual(self.heard(), "NICK ann_")
        self.say(":srv 001 ann_ :Welcome")
        self.assertEqual(self.heard(), "JOIN #pico")
        self.say(":ann_!a@h JOIN #pico")
        self.assertEqual(self.bar().replace("!", "").replace("+", ""), " 1:server  2:#pico")

    def test_starting(self):
        # no nickname, and no server
        self.server.close()
        self.start("-p", "-k", f"127.0.0.1:{self.port}", env={"IRCPASS": "secret"})
        self.t.read()
        self.t.type("not one\r")
        self.assertIn(b"A nickname is one word", self.t.raw)
        self.t.type("ann\r")
        time.sleep(0.5)
        self.t.read()
        self.assertIn("Connection refused", " ".join(self.shown()))
        self.assertIn("/connect tries", " ".join(" ".join(self.shown()).split()))
        with open(os.path.join(self.work, "ran")) as f:
            self.assertEqual(f.read(), f"nc 127.0.0.1 {self.port}\n")
        self.t.type("\033[11~")
        self.assertIn("complete a nickname", " ".join(" ".join(self.shown()).split()))
        os.kill(self.t.pid, signal.SIGTERM)
        self.assertTrue(self.t.finished())
        self.assertEqual(self.t.status, 0)


if __name__ == "__main__":
    IRC = os.path.abspath(sys.argv.pop(1))
    unittest.main()
