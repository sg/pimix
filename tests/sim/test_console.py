"""Uses the PicoCalc's own screen and keyboard: types at the keyboard, and reads the screen
back from the pictures picocalc-sim saves of it."""

import glob
import os
import re
import time
import unittest

from board import BOARD, BUILD
from screen import read_fnt
from simulator import REPO, UF2, Simulator

FONTS = os.path.join(REPO, "user", "root", "lib", "fonts")
# the prompt /etc/profile sets, as it reads on the screen and as it comes from the serial port
PROMPT = r"(?m)^/\S* #$"
SERIAL_PROMPT = r"(?m)^/\S* # $"


def shown(r, g, b):
    """A colour as it comes back from the panel, which keeps 5 bits of red, 6 of green and 5
    of blue."""
    r, g, b = r >> 3, g >> 2, b >> 3
    return (r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2)


BLACK = shown(0, 0, 0)
GREY = shown(170, 170, 170)
WHITE = shown(255, 255, 255)


class ConsoleTest(unittest.TestCase):
    # what picocalc-sim is started with besides the options every test here needs
    ARGS = ()

    def setUp(self):
        # --fast for the reason given in test_system.py: the commands here go in at the serial
        # port, and what they write to the screen's terminal is what is looked at
        self.sim = Simulator(UF2, terminal=True, keyboard=True, args=("--fast",) + self.ARGS)
        self.addCleanup(self.sim.close)
        try:
            self.sim.expect(SERIAL_PROMPT, timeout=10)
        except AssertionError:
            self.sim.send("\r")
            self.sim.expect(SERIAL_PROMPT, timeout=20)
        screen = self.sim.expect_screen(PROMPT)
        # An older picocalc-sim sends the high byte of every 16-bit SPI word twice, which leaves
        # black and white as they are and no other colour.
        self.colours_right = screen.colours(0, 1)[1] != (173, 182, 107)

    def need_colours(self):
        if not self.colours_right:
            self.skipTest("this picocalc-sim shows the wrong colours")

    def command(self, text, timeout=30):
        """Types a command at the serial port and returns what it printed there."""
        self.sim.send(text + "\r")
        match = self.sim.expect("(?m)" + re.escape(text) + r"\n((?s:.*?))" + SERIAL_PROMPT[4:], timeout=timeout)
        return match.group(1)

    def draw(self, text, expect):
        """Writes to the terminal on the screen, cleared first; text is as printf takes it.
        Returns the screen once it shows what the regular expression describes."""
        self.assertEqual(self.command(f"printf '\\033c{text}' > /dev/tty0"), "")
        return self.sim.expect_screen(expect)

    def test_boot(self):
        screen = self.sim.screen()
        self.assertEqual((screen.cols, screen.rows), (53, 40))
        self.assertRegex("\n".join(screen.lines[:8]),
                         r"^\n-{40}\n Pimix \S+\n Copyright 2026\n Steve Gibson <steve@stevegibson\.com>\n-{40}\n\ncpu: ")
        for line in (BOARD.memory_line, "Welcome to Pimix.", "/root #"):
            self.assertIn(line, screen.lines)
        self.assertRegex(screen.text, r"(?m)^keyboard controller: firmware \d+\.\d+$")
        if self.colours_right:
            self.assertEqual([screen.colours(*at) for at in ((0, 1), (1, 2), (1, 3), (1, 4), (0, 5), (0, 7))],
                             [(BLACK, WHITE), (BLACK, shown(0x55, 0xff, 0xff))] + [(BLACK, WHITE)] * 4)
        self.assertEqual(self.command("stty size < /dev/tty0"), "40 53\n")
        # what is written to the console is seen at the serial port and on the screen
        self.assertEqual(self.command("echo to both > /dev/console"), "to both\n")
        self.sim.expect_screen(r"(?m)^/root # to both$")

    def test_keyboard(self):
        self.sim.type("echo $TERM; tty\n")
        self.sim.expect_screen(r"(?m)^linux\n/dev/tty0\n/root #$")
        self.sim.type("echo abX")
        self.sim.key("backspace")
        self.sim.type("c\n")
        self.sim.expect_screen(r"(?m)^abc\n/root #$")

        # Ctrl and C, and Shift and Esc, which the keyboard marks Brk, both interrupt
        self.sim.type("sleep 1000\n")
        self.sim.key("ctrl+c")
        self.sim.type("echo one\n")
        self.sim.expect_screen(r"(?m)^one\n/root #$")
        self.sim.type("sleep 1000\n")
        self.sim.key("brk")
        self.sim.type("echo two\n")
        self.sim.expect_screen(r"(?m)^two\n/root #$")

        self.sim.type("sleep 1000\n")
        self.sim.key("ctrl+z")
        self.sim.expect_screen(r"(?m)^\[1\]\+ +Stopped +sleep 1000\n/root #$")
        # 128 and the number of SIGTERM
        self.sim.type("kill %1; wait %1; echo $?\n")
        self.sim.expect_screen(r"(?m)^143\n/root #$")

    def test_editing_at_the_keyboard(self):
        # Home, then Shift and Right to move a word
        self.sim.type("echo one two")
        self.sim.key("home")
        self.sim.key("shift+right")
        self.sim.type(" zero\n")
        self.sim.expect_screen(r"(?m)^zero one two\n/root #$")
        self.sim.key("up")
        self.sim.type("\n")
        self.sim.expect_screen(r"(?m)^/root # echo zero one two\nzero one two\n/root #$")
        self.sim.type("unam")
        self.sim.key("tab")
        self.sim.type("-s\n")
        self.sim.expect_screen(r"(?m)^/root # uname -s\nPimix\n/root #$")
        # a line wider than the screen goes on to the next row
        self.sim.type("echo " + "x" * 60 + "\n")
        self.sim.expect_screen(r"(?m)^/root # echo x{40}\nx{20}\nx{53}\nx{7}\n/root #$")

    def test_four_terminals(self):
        first = self.sim.screen().text
        self.sim.key("alt+f2")
        # this one has had none of the kernel's messages, only its shell's greeting
        self.sim.expect_screen(r"\AWelcome to Pimix\.\n/root #$")
        self.sim.type("tty\n")
        self.sim.expect_screen(r"(?m)^/dev/tty1\n/root #$")
        self.sim.key("alt+f4")
        self.sim.type("tty\n")
        self.sim.expect_screen(r"(?m)^/dev/tty3\n/root #$")
        self.sim.key("alt+f1")
        self.assertEqual(self.sim.expect_screen(r"firmware").text, first)
        # what is written to a terminal that is not on the screen is there when it comes back
        self.assertEqual(self.command("echo meanwhile > /dev/tty1"), "")
        self.sim.key("alt+f2")
        self.sim.expect_screen(r"(?m)^/root # meanwhile$")

    def test_colours_and_attributes(self):
        self.need_colours()
        screen = self.draw(r"\033[5;10Hxy\033[1;31mR\033[0;44mB\033[m\033[7mV\033[m\033[4mU\033[m"
                           r"\033[92;45mG\033[38;5;196;48;5;21mX\033[38;2;0;200;200mC", "xyRBV.GXC")
        # the underlined one does not read as its letter, having a line through its last row
        self.assertEqual(screen.lines[4], " " * 9 + "xyRBV?GXC")
        self.assertEqual(screen.colours(9, 4), (BLACK, WHITE))
        # bold is shown as the brighter of the two shades of a colour
        self.assertEqual(screen.colours(11, 4), (BLACK, shown(255, 85, 85)))
        self.assertEqual(screen.colours(12, 4), (shown(0, 0, 170), WHITE))
        self.assertEqual(screen.colours(13, 4), (GREY, BLACK))
        # underlining is the bottom row of pixels
        self.assertEqual(screen.cell(14, 4)[7], [WHITE] * 6)
        self.assertEqual(screen.colours(15, 4), (shown(170, 0, 170), shown(85, 255, 85)))
        # colours given by number or as red, green and blue become the nearest of the sixteen
        self.assertEqual(screen.colours(16, 4), (shown(0, 0, 170), shown(255, 85, 85)))
        self.assertEqual(screen.colours(17, 4)[1], shown(0, 170, 170))

    def test_bold_without_a_colour(self):
        self.need_colours()
        cyan = shown(85, 255, 255)
        screen = self.draw(r"a\033[1mb\033[22mc\033[1md\033[37me\033[97mf\033[39mg\0337\033[m\0338h\033[7mi\033[mj",
                           "abcdefghij")
        self.assertEqual([screen.colours(x, 0) for x in range(8)],
                         [(BLACK, c) for c in (WHITE, cyan, WHITE, cyan, WHITE, WHITE, cyan, cyan)])
        # the darker shade, as backgrounds have only the first eight colours
        self.assertEqual(screen.colours(8, 0), (shown(0, 170, 170), BLACK))
        self.assertEqual(screen.colours(9, 0), (BLACK, WHITE))

    def test_setting_the_colours_of_text(self):
        self.need_colours()
        cyan, green, light = shown(85, 255, 255), shown(0, 170, 0), shown(85, 255, 85)
        text = r"a\033[1mb\033[m\033[97;44mc\033[m\033[31md\033[m\033[7me\033[mf\033[1;4mg\033[m"

        def papers_and_inks(screen, columns):
            return [screen.colours(x, 0) for x in columns]

        self.assertEqual(self.command("setcolor"), "text: bright-white\nbold: bright-cyan\n")
        self.draw(text, "^abcdef")
        # what is on the screen changes, except where a program asked for another colour
        self.assertEqual(self.command("setcolor -b bright-green green; setcolor"), "text: green\nbold: bright-green\n")
        others = [(shown(0, 0, 170), WHITE), (BLACK, shown(170, 0, 0))]
        wanted = [(BLACK, green), (BLACK, light)] + others + [(green, BLACK), (BLACK, green)]
        self.assertEqual(papers_and_inks(self.sim.expect_screen("^abcdef"), range(6)), wanted)
        self.assertEqual(self.sim.screen().cell(6, 0)[7], [light] * 6)
        # and so does what is written after
        self.assertEqual(papers_and_inks(self.draw(text, "^abcdef"), range(6)), wanted)
        # each by itself leaves the other as it is
        self.assertEqual(self.command("setcolor white; setcolor -b yellow; setcolor"), "text: white\nbold: yellow\n")
        self.assertEqual(papers_and_inks(self.sim.expect_screen("^abcdef"), (0, 1)),
                         [(BLACK, GREY), (BLACK, shown(170, 85, 0))])
        # from the screen itself, and on a terminal that is not shown and one not yet used
        self.sim.key("alt+f2")
        self.sim.expect_screen(r"\AWelcome to Pimix\.\n/root #$")
        self.sim.type("clear; setcolor -b red magenta\n")
        self.sim.expect_screen(r"\A/root #$")
        for key in ("alt+f3", "alt+f1"):
            self.sim.key(key)
            screen = self.sim.expect_screen(r"^Welcome" if key == "alt+f3" else "^abcdef")
            self.assertEqual(screen.colours(0, 0), (BLACK, shown(170, 0, 170)))
        self.assertEqual(self.command("setcolor -d; setcolor"), "text: bright-white\nbold: bright-cyan\n")
        self.assertEqual(papers_and_inks(self.sim.expect_screen("^abcdef"), (0, 1)), [(BLACK, WHITE), (BLACK, cyan)])
        for wrong in ("black", "bright-black", "bright-", "-b mauve", "-d red", "red green", "-x", "''"):
            with self.subTest(wrong=wrong):
                self.assertRegex(self.command(f"setcolor {wrong}; echo $?"), r"(?s)usage: setcolor .*\n2\n\Z")
        self.assertEqual(self.command("setcolor"), "text: bright-white\nbold: bright-cyan\n")

    def test_moving_and_erasing(self):
        def lines(text, expect):
            return self.draw(text, expect).lines

        self.assertEqual(lines(r"ABCDEFGHIJ\033[1;4H\033[K", r"^ABC$")[0], "ABC")
        self.assertEqual(lines(r"ABCDEFGHIJ\033[1;4H\033[1K", r"EFGHIJ$")[0], "    EFGHIJ")
        self.assertEqual(lines(r"ABCDEF\033[1;3H\033[2P", r"^ABEF$")[0], "ABEF")
        self.assertEqual(lines(r"ABCDEF\033[1;3H\033[2@", r"^AB  CDEF$")[0], "AB  CDEF")
        self.assertEqual(lines(r"ABCDEF\033[1;3H\033[2X", r"^AB  EF$")[0], "AB  EF")
        self.assertEqual(lines(r"ABCDEF\033[1;3H\033[4hxy\033[4lZ", r"^ABxyZDEF$")[0], "ABxyZDEF")
        self.assertEqual(lines(r"a\tb\tc", r"^a       b       c$")[0], "a       b       c")
        self.assertEqual(lines(r"abc\b\bX\rY", r"^YXc$")[0], "YXc")
        self.assertEqual(lines(r"\033[3;3HA\033[AB\033[2BC\033[4DD\033[2CE\033[HF", r"(?m)^ D  E$")[:4],
                         ["F", "   B", "  A", " D  E"])
        self.assertEqual(lines(r"1\n2\n3\033[2;1H\033[J", r"^1$")[:3], ["1", "", ""])
        self.assertEqual(lines(r"1\n2\n3\033[2;1H\033[1J", r"^\n\n3$")[:3], ["", "", "3"])
        self.assertEqual(lines(r"ab\033[s\033[10;10HX\033[uc\0337\033[HY\0338d", r"^Ybcd")[0], "Ybcd")
        # the 53 columns of a line and no more, the rest going to the next
        wrapped = lines("w" * 60, r"(?m)^w{7}$")
        self.assertEqual(wrapped[:2], ["w" * 53, "w" * 7])
        self.assertEqual(lines(r"\033[?7l" + "w" * 60 + "X", r"X$")[:2], ["w" * 52 + "X", ""])

    def test_scrolling_part_of_the_screen(self):
        def lines(text, expect, count):
            return self.draw(text, expect).lines[:count]

        self.assertEqual(lines(r"1\n2\n3\n4\n5\033[2;4r\033[4;1H\nX", r"(?m)^X$", 5), ["1", "3", "4", "X", "5"])
        self.assertEqual(lines(r"1\n2\n3\n4\n5\033[2;4r\033[2;1H\033MX", r"(?m)^X$", 5), ["1", "X", "2", "3", "5"])
        self.assertEqual(lines(r"A\nB\nC\033[2;1H\033[L", r"(?m)^C$", 4), ["A", "", "B", "C"])
        self.assertEqual(lines(r"A\nB\nC\033[1;1H\033[M", r"^B\nC$", 3), ["B", "C", ""])
        self.assertEqual(lines(r"A\nB\nC\033[2S", r"^C$", 3), ["C", "", ""])
        self.assertEqual(lines(r"A\nB\nC\033[2T", r"(?m)^C$", 5), ["", "", "A", "B", "C"])
        # with the origin set to the part that scrolls, rows are counted from its top
        self.assertEqual(lines(r"\033[3;6r\033[?6h\033[2;2HX\033[?6l\033[r", r"X", 4), ["", "", "", " X"])

    def test_scrolling_the_whole_screen(self):
        self.assertEqual(self.command(r"printf '\033c' > /dev/tty0; seq 1 100 > /dev/tty0"), "")
        numbers = [str(n) for n in range(62, 101)]
        screen = self.sim.expect_screen(r"(?m)^100$")
        self.assertEqual(screen.lines, numbers + [""])
        # places are where they were before anything scrolled
        screen = self.draw_more(r"\033[1;1HTOP\033[40;1HBOTTOM", "BOTTOM")
        self.assertEqual(screen.lines, ["TOP"] + numbers[1:] + ["BOTTOM"])
        screen = self.draw_more(r"\033[1;1H\033M\033MUP", "UP")
        self.assertEqual(screen.lines, ["UP", "", "TOP"] + numbers[1:38])
        # another terminal and back, which draws the whole screen again
        self.sim.key("alt+f2")
        self.sim.expect_screen(r"^Welcome")
        self.sim.key("alt+f1")
        # the whole screen is drawn again from the top, so the bottom row shows it has finished
        self.assertEqual(self.sim.expect_screen(r"(?sm)\AUP$.*^99$").lines, ["UP", "", "TOP"] + numbers[1:38])

    def expect_lines(self, lines, timeout=10):
        """Waits for the screen to show exactly these lines."""
        self.assertEqual(self.sim.expect_screen(r"\A" + re.escape("\n".join(lines).rstrip("\n")) + r"\n*\Z", timeout).lines, lines)

    def numbered(self, last):
        """Writes the numbers up to this one, a line each, and returns a function that gives the
        40 lines the screen should show when it is scrolled back by so many."""
        self.assertEqual(self.command(rf"printf '\033c' > /dev/tty0; seq 1 {last} > /dev/tty0"), "")
        lines = [str(n) for n in range(1, last + 1)] + [""]
        self.expect_lines(lines[-40:])
        return lambda back: lines[len(lines) - 40 - back:len(lines) - back]

    def test_scrolling_back(self):
        at = self.numbered(100)
        # one line at a time, first with Ctrl and then, once scrolled back, without
        self.sim.key("ctrl+up")
        self.expect_lines(at(1))
        self.sim.key("up")
        self.expect_lines(at(2))
        self.sim.key("ctrl+down")
        self.expect_lines(at(1))
        # nothing is drawn below the last line, however often the key is pressed
        for _ in range(3):
            self.sim.key("ctrl+down")
        self.expect_lines(at(0))
        # a page at a time, which stops at the oldest line
        self.sim.key("ctrl+shift+up")
        self.expect_lines(at(39))
        self.sim.key("shift+up")
        self.expect_lines(at(61))
        self.assertEqual(at(61)[0], "1")
        self.sim.key("shift+down")
        self.expect_lines(at(22))
        self.sim.key("home")
        self.expect_lines(at(61))
        self.sim.key("end")
        self.expect_lines(at(0))

        # Esc goes to the bottom and is not typed, or the shell would take it and the e as one key
        self.sim.key("ctrl+shift+up")
        self.expect_lines(at(39))
        self.sim.key("esc")
        self.expect_lines(at(0))
        self.sim.key("ctrl+up")
        self.expect_lines(at(1))
        self.sim.key("esc")
        self.sim.type("echo typed\n")
        self.sim.expect_screen(r"(?m)^echo typed\ntyped\n/root #$")
        # any other key goes there too, and is typed
        self.sim.key("ctrl+shift+up")
        self.sim.expect_screen(r"\A2\d\n")
        self.sim.type("echo again\n")
        self.sim.expect_screen(r"(?m)^/root # echo again\nagain\n/root #$")
        # at the bottom, the arrows are the shell's
        self.sim.key("up")
        self.sim.expect_screen(r"(?m)^/root # echo again$\Z")

    def test_writing_to_a_screen_scrolled_back(self):
        at = self.numbered(100)
        self.sim.key("ctrl+shift+up")
        self.sim.key("up")
        self.expect_lines(at(40))
        # the lines being read stay where they are, whatever is written below them
        self.assertEqual(self.command("seq 101 130 > /dev/tty0"), "")
        time.sleep(0.5)
        self.assertEqual(self.sim.screen().lines, at(40))
        self.sim.key("esc")
        self.expect_lines([str(n) for n in range(92, 131)] + [""])
        # what changes on the part of the terminal that can still be seen is drawn there
        self.sim.key("ctrl+up")
        self.sim.key("up")
        self.sim.expect_screen(r"\A90\n")
        self.draw_more(r"\033[3;1HTHREE\033[5;1H\033[K\033[40;1HBELOW", "THREE")
        screen = self.sim.screen().lines
        self.assertEqual(screen, ["90", "91", "92", "93", "THREE", "95", ""] + [str(n) for n in range(97, 130)])
        self.sim.key("esc")
        self.sim.expect_screen(r"(?m)^BELOW$")

    def test_what_is_kept(self):
        # as many lines as there is room for, the oldest going first
        self.numbered(2000)
        self.sim.key("ctrl+up")
        self.sim.key("home")
        self.expect_lines([str(n) for n in range(938, 978)])
        self.assertEqual(self.command("seq 2001 2003 > /dev/tty0"), "")
        self.expect_lines([str(n) for n in range(941, 981)])
        # each terminal has its own, and is where it was left
        self.sim.key("alt+f2")
        self.sim.expect_screen(r"\AWelcome")
        self.sim.key("ctrl+up")
        self.sim.key("alt+f1")
        self.expect_lines([str(n) for n in range(941, 981)])
        # the console's sequence for erasing them too, and part of the screen that scrolls
        self.draw_more(r"\033[3J\033[HA\nB\nC\033[1;3r\033[3;1H\nD\033[r", r"\AB\nC\nD$")
        self.sim.key("ctrl+shift+up")
        time.sleep(0.5)
        self.assertEqual(self.sim.screen().lines[:4], ["B", "C", "D", ""])

    def test_colours_scrolled_back(self):
        self.need_colours()
        self.draw(r"\033[1;31mRED\033[m", "RED")
        self.draw_more(r"\033[40;1H\n\n", r"\A\n*\Z")
        self.sim.key("ctrl+up")
        self.sim.key("up")
        screen = self.sim.expect_screen(r"\ARED")
        self.assertEqual(screen.colours(0, 0), (BLACK, shown(255, 85, 85)))
        # there is no cursor where nothing can be typed
        for _ in range(8):
            self.assertEqual(self.sim.screen().text.strip(), "RED")
            time.sleep(0.15)

    def draw_more(self, text, expect):
        self.assertEqual(self.command(f"printf '{text}' > /dev/tty0"), "")
        return self.sim.expect_screen(expect)

    def test_line_drawing(self):
        # the VT100's line-drawing set, and the same characters in UTF-8
        screen = self.draw(r"\033(0lqwk\033(B\n\033(0tqnu\n\033(0mqvj x a\033(B q\n"
                           r"\342\224\214\342\224\200\342\224\220\342\224\202\303\251", r"q")
        # where code page 437 has them, as the font the system starts with does
        self.assertEqual(screen.codes[0][:4], [0xda, 0xc4, 0xc2, 0xbf])
        self.assertEqual(screen.codes[1][:4], [0xc3, 0xc4, 0xc5, 0xb4])
        self.assertEqual(screen.codes[2][:8], [0xc0, 0xc4, 0xc1, 0xd9, 0x20, 0xb3, 0x20, 0xb1])
        self.assertEqual(screen.lines[2][9], "q")
        # a character the font has no glyph for is a question mark
        self.assertEqual(screen.codes[3][:5], [0xda, 0xc4, 0xbf, 0xb3, ord("?")])

    def test_cursor(self):
        self.need_colours()
        def papers(seconds):
            # the colour behind the place the cursor is at, over more than one blink
            seen = set()
            end = time.monotonic() + seconds
            while time.monotonic() < end:
                seen.add(self.sim.screen().colours(2, 0)[0])
                time.sleep(0.1)
            return seen

        self.draw("ab", "^ab$")
        self.assertEqual(papers(1.5), {BLACK, WHITE})
        self.draw(r"ab\033[?25l", "^ab$")
        self.assertEqual(papers(1.5), {BLACK})
        self.draw_more(r"\033[?25h", "^ab$")
        self.assertEqual(papers(1.5), {BLACK, WHITE})

    def test_fonts(self):
        for path in sorted(glob.glob(os.path.join(FONTS, "*.fnt"))):
            name = os.path.basename(path)[:-4]
            font = read_fnt(path)
            width, height = font[0], font[1]
            cols, rows = 320 // width, 320 // height
            with self.subTest(font=name):
                self.assertEqual(self.command(f"setfont {name}; stty size < /dev/tty0"), f"{rows} {cols}\n")
                self.assertEqual(self.command(f"seq 1 {rows + 20} > /dev/tty0"), "")
                screen = self.sim.expect_screen(rf"(?m)^{rows + 20}$", font=font)
                self.assertEqual(screen.lines, [str(n) for n in range(22, rows + 21)] + [""])
                for back, key in enumerate(("ctrl+up", "up", "up"), 1):
                    self.sim.key(key)
                    screen = self.sim.expect_screen(rf"(?sm)\A{22 - back}$.*^{rows + 21 - back}$", font=font)
                    self.assertEqual(screen.lines, [str(n) for n in range(22 - back, rows + 22 - back)])
                # the pixels beside and below the characters, where there are any, stay clear
                # however the picture has been scrolled
                spare = [p for row in screen.pixels for p in row[cols * width:]]
                spare += [p for row in screen.pixels[rows * height:] for p in row]
                self.assertEqual(set(spare) - {BLACK}, set())
        self.assertEqual(self.command("setfont -d; stty size < /dev/tty0"), "40 53\n")
        self.assertEqual(self.command("echo back > /dev/tty0"), "")
        self.sim.expect_screen(r"^back$")
        self.assertIn("not a font", self.command("setfont /etc/motd"))

    def test_editor(self):
        self.sim.type("kilo /tmp/t.c\n")
        screen = self.sim.expect_screen(r"F1 Save F2 Quit F3 Find F4 Mark$")
        self.assertRegex(screen.lines[38], r"^/tmp/t\.c +1/0")
        self.sim.type("int main(void) {\n")
        self.sim.key("tab")
        self.sim.type("return 42; // answer\n}")
        self.sim.key("up")
        self.sim.key("home")
        self.sim.type("X")
        self.sim.key("end")
        self.sim.type("Y")
        screen = self.sim.expect_screen(r"(?m)answerY$")
        self.assertEqual(screen.lines[:4], ["int main(void) {", "X return 42; // answerY", "  }", "~"])
        self.assertRegex(screen.lines[38], r"^/tmp/t\.c \(modified\) +2/3")
        if self.colours_right:
            # words the language keeps, numbers and comments each have a colour
            inks = [screen.colours(col, 1)[1] for col in (2, 9, 13)]
            self.assertEqual(inks, [shown(255, 255, 85), shown(255, 85, 85), shown(0, 170, 170)])
        # found text is shown where it is, and Esc goes back to where the search began
        self.sim.key("f3")
        self.sim.type("main")
        screen = self.sim.expect_screen(r"(?m)^Search: main")
        self.sim.key("enter")
        self.sim.type("Z")
        self.sim.expect_screen(r"(?m)^int Zmain")
        self.sim.key("f1")
        self.sim.expect_screen(r"(?m)^/tmp/t\.c  +1/3")
        self.sim.key("f2")
        self.sim.expect_screen(r"^/root #$")
        self.assertEqual(self.command("cat /tmp/t.c"), "int Zmain(void) {\nX\treturn 42; // answerY\n\t}\n")
        # The terminal is as it was before the editor, which takes its keys as they are typed. It
        # is looked at from the shell on it, since that shell's own line editor has it in raw
        # mode while it waits at the prompt, and puts back what it found before it runs a command.
        self.sim.type("stty > /tmp/modes\n")
        self.sim.expect_screen(r"(?m)^/root # stty > /tmp/modes\n/root #$")
        self.assertIn(" icanon iexten echo ", self.command("cat /tmp/modes"))

        # at the serial port, where Ctrl with S, F and Q do what the function keys do
        self.sim.send("kilo /tmp/t.c\r")
        self.sim.expect(r"Zmain\((?s:.*)F4")
        # Ctrl-D and Ctrl-U do nothing, rather than going into the text
        self.sim.send("\x1b[B\x1b[4~ \x04\x15end\x13\x11")
        # the prompt follows the sequences that clear the screen
        self.sim.expect(r"\x1b\[H/root # $")
        self.assertEqual(self.command("sed -n 2p /tmp/t.c; stty size"), "X\treturn 42; // answerY end\n24 80\n")

    def test_editor_keys_and_a_new_size(self):
        self.assertEqual(self.command("echo one two three > /tmp/words"), "")
        self.sim.type("kilo /tmp/words\n")
        self.sim.expect_screen(r"F4 Mark$")
        # Shift with an arrow moves by a word, and Ctrl with Tab takes a tab from the line's start
        self.sim.key("shift+right")
        self.sim.key("shift+right")
        self.sim.type("X")
        self.sim.key("home")
        self.sim.key("tab")
        self.sim.expect_screen(r"(?m)^  one twoX three$")
        self.sim.key("ctrl+tab")
        self.sim.expect_screen(r"(?m)^one twoX three$")
        # a font of another size while the editor is running: it draws itself again to fit
        font = read_fnt(os.path.join(FONTS, "HP8x8.fnt"))
        self.assertEqual(self.command("setfont HP8x8"), "")
        screen = self.sim.expect_screen(r"F4 Mark$", font=font)
        self.assertEqual((screen.cols, len(screen.lines[38])), (40, 40))
        self.assertEqual(screen.lines[0], "one twoX three")
        self.assertEqual(screen.lines[39], "F1 Save F2 Quit F3 Find F4 Mark")

    def test_vi(self):
        self.assertEqual(self.command("seq 100 | sed 's/$/ line/' > /tmp/lines"), "")
        self.sim.type("vi /tmp/lines\n")
        screen = self.sim.expect_screen(r'(?m)^"/tmp/lines" 100 lines')
        self.assertEqual((screen.lines[0], screen.lines[38]), ("1 line", "39 line"))
        self.sim.type("dwihello, ")
        self.sim.key("esc")
        self.sim.expect_screen(r"(?m)\Ahello, line$")
        self.sim.type("/5. l\n")
        screen = self.sim.expect_screen(r"(?m)50/100,1 ")
        self.assertIn("50 line", screen.lines)
        self.sim.key("down")
        self.sim.type("ddp:%s/line$/LINE/\n")
        self.sim.expect_screen(r"(?m)100 (lines|substitutions)")
        # a font of another size while it is running: it draws itself again to fit
        font = read_fnt(os.path.join(FONTS, "HP8x8.fnt"))
        self.assertEqual(self.command("setfont HP8x8"), "")
        screen = self.sim.expect_screen(r"(?m)^100 LINE$", font=font)
        self.assertEqual((screen.cols, len(screen.lines), screen.lines[39][:17]), (40, 40, "100 substitutions"))
        self.assertEqual(self.command("setfont -d"), "")
        self.sim.expect_screen(r"(?m)^100 LINE$")
        self.sim.type("ggu:w /tmp/undone\n")
        self.sim.expect_screen(r"(?m)^\"/tmp/undone\" 100 lines")
        self.sim.type("ZZ")
        self.sim.expect_screen(r"/root #$")
        self.assertEqual(self.command("sed -n '1p;50,52p' /tmp/lines; wc -l < /tmp/lines"), "hello, line\n50 line\n52 line\n51 line\n100\n")

        # at the serial port, with a shell command run from it, stopping it, and view
        self.sim.send("vi /tmp/lines\r")
        self.sim.expect(r"100 lines")
        self.sim.send(":2,3!sort -r\r")
        self.sim.expect(r"2 lines filtered")
        self.sim.send(":!echo $((6*7))\r")
        self.sim.expect(r"42\s+\[Press Enter\]")
        self.sim.send("\r\x1a")
        self.sim.expect(r"/root # $")
        self.sim.send("fg\r")
        self.sim.expect(r"3 line(?s:.*)2 line")
        self.sim.send("ZZ")
        self.sim.expect(r"/root # $")
        self.assertEqual(self.command("sed -n 2,3p /tmp/lines; ls /tmp/lines*"), "3 line\n2 line\n/tmp/lines\n")
        self.sim.send("view /tmp/lines\r")
        self.sim.expect(r"read only")
        self.sim.send(":q\r")
        self.sim.expect(r"/root # $")

    def test_the_colours_of_the_prompt_and_of_ls(self):
        self.need_colours()
        green, blue, red = shown(85, 255, 85), shown(85, 85, 255), shown(255, 85, 85)
        self.sim.type("clear\n")
        self.sim.expect_screen(r"\A/root #\Z")
        self.sim.type("ls -d /bin /bin/ls /etc/motd\n")
        screen = self.sim.expect_screen(r"(?m)^/etc/motd\n/root #$")
        self.assertEqual([screen.colours(x, 0)[1] for x in (0, 4, 6, 8)], [green, green, WHITE, WHITE])
        self.assertEqual([screen.colours(1, y)[1] for y in (1, 2, 3)], [blue, green, WHITE])
        self.sim.type("ls -d /bin | cat; grep --color=auto oo /etc/passwd\n")
        screen = self.sim.expect_screen(r"(?m)^/bin\nroot:.*(\n.*)*\n/root #$")
        row = screen.lines.index("/bin", 4)
        self.assertEqual(screen.colours(1, row)[1], WHITE)
        self.assertEqual([screen.colours(x, row + 1)[1] for x in (0, 1, 2, 3)], [WHITE, red, red, WHITE])

    def test_a_panic_is_shown(self):
        # the image the tests of the whole system use, which has a device that stops the kernel
        sim = Simulator(os.path.join(BUILD, "tests", "system", "system_test.uf2"), terminal=True,
                        keyboard=True, args=("--fast",))
        self.addCleanup(sim.close)
        sim.expect_screen(PROMPT)
        # another terminal is on the screen when it happens
        sim.key("alt+f2")
        sim.expect_screen(r"^Welcome")
        sim.send("\recho > /dev/panic\r")
        sim.expect(r"panic: asked for with 1 bytes written to /dev/panic\n", panic_ok=True)
        screen = sim.expect_screen(r"(?m)^panic: asked for with 1 bytes written to /dev/panic$")
        self.assertIn("keyboard controller: firmware", screen.text)

    def test_restart_keys(self):
        self.sim.key("ctrl+alt+del")
        self.sim.expect(r"The system is going down\.\n(?s:.*)Restarting\.\n")
        self.sim.expect(r"(?m)Pimix \S+\n(?s:.*)" + SERIAL_PROMPT[4:], timeout=20)
        self.sim.expect_screen(PROMPT)


class ControllerTest(ConsoleTest):
    """The keyboard controller's other work: the battery and the two backlights."""

    ARGS = ("--battery", "42", "--charging")

    def test_battery_and_backlights(self):
        self.assertEqual(self.command("cat /dev/battery"), "42 charging\n")
        # the controller's firmware 1.6 rounds the keyboard's light down to a step of 32
        self.assertEqual(self.command("echo 40 > /dev/kbdlight; cat /dev/kbdlight"), "32\n")
        self.assertEqual(self.command("echo 300 > /dev/kbdlight; echo $?"), "-sh: write error: Invalid argument\n1\n")

        def brightest():
            return max(sum(p) for row in self.sim.screen().pixels for p in row)

        # and the screen's to a step of 16, no higher than 240
        self.assertEqual(self.command("echo 255 > /dev/backlight; cat /dev/backlight"), "240\n")
        full = brightest()
        self.assertEqual(self.command("echo 60 > /dev/backlight; cat /dev/backlight"), "48\n")
        self.assertLess(brightest(), full)
        self.assertEqual(self.command("echo 255 > /dev/backlight"), "")
        self.assertEqual(brightest(), full)


class JcsControllerTest(ConsoleTest):
    """jcs's rewrite of the controller's firmware, which takes the lights in steps and is told to
    switch the power off in a way of its own."""

    ARGS = ("--kbd-firmware", "jcs")

    def test_lights_and_power_off(self):
        self.assertIn("keyboard controller: jcs's firmware 0.9\n", self.sim.output)
        # a level goes to the nearest of ten steps for the screen and four for the keyboard, and
        # reads back as that step's level
        self.assertEqual(self.command("echo 80 > /dev/backlight; cat /dev/backlight"), "85\n")
        self.assertEqual(self.command("echo 100 > /dev/kbdlight; cat /dev/kbdlight"), "85\n")
        self.sim.send("poweroff -f\r")
        self.sim.expect(r"Power off\.\n")
        deadline = time.monotonic() + 10
        while "powered off by the southbridge" not in self.sim.log:
            self.assertLess(time.monotonic(), deadline, self.sim.log)
            time.sleep(0.05)


class OldControllerTest(ConsoleTest):
    """clockworkpi's firmware 1.2, which gives no version and cannot switch the power off."""

    ARGS = ("--kbd-firmware", "1.2")

    def test_version_and_power_off(self):
        self.assertIn("keyboard controller: firmware 1.4 or older\n", self.sim.output)
        self.sim.send("poweroff -f\r")
        self.sim.expect(r"The system has stopped\.\n")


# the tests of the screen run once, in the class they are written in
for name in [n for n in dir(ConsoleTest) if n.startswith("test_")]:
    for test in (ControllerTest, JcsControllerTest, OldControllerTest):
        setattr(test, name, None)


if __name__ == "__main__":
    unittest.main()
