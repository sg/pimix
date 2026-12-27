"""Compiling on the device: cc, with the compiler and libraries of the SD card that
tools/mkcard makes, and ld and ar from the system's own programs. The card's files are what
./build.sh card lays out in build/card."""

import os
import re
import shutil
import tempfile
import unittest

import cards
from board import BOARD, BUILD
from simulator import Simulator

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TREE = os.path.join(BUILD, "card", "mnt", "sd")
SBASE = os.path.join(REPO, "third_party", "sbase")
LIBSBASE = os.path.join(BUILD, "user", "sbase", "libsbase.a")
PROMPT = r"(?m)^/\S* # $"

# what a program compiled here leans on: constructors, what runs at exit, arithmetic the
# processor leaves to helper functions, copies of structures, and constants with addresses in
FEATURES = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct big { int a[40]; const char *name; };
static const char *const greetings[] = { "first", "second", "third" };
static int built;
static void build(void) __attribute__((constructor));
static void build(void) { built = 7; }
static void last(void) { printf("at exit\n"); }

static struct big copy(struct big b) { b.a[39] += 1; return b; }

int main(int argc, char **argv)
{
    struct big x, y;
    long long n = 123456789012345LL;
    unsigned long long u = 0xfedcba9876543210ULL;
    double d = 2.5;
    float f = 1.25f;

    atexit(last);
    memset(&x, 0, sizeof x);
    x.a[39] = 41;
    x.name = greetings[argc];
    y = copy(x);
    printf("built %d\n", built);
    printf("%s %d %s\n", y.name, y.a[39], argv[0]);
    printf("%lld %lld %llu\n", n / 1000, n % 1000, u >> 4);
    printf("%.3f %.2f %d\n", d * d / 3.0, (double)(f * 4.0f), (int)(d * 1000));
    printf("%ld\n", strtol("-42", NULL, 10) * 3);
    return 3;
}
"""


MAKE_FILES = {
    "Makefile": "CC = cc\nCFLAGS = -O1\n\ntimes: main.o libtimes.a\n\t$(CC) -o $@ main.o -L. -ltimes\n\n"
                "libtimes.a: twice.o thrice.o\n\tar rcs $@ twice.o thrice.o\n",
    "twice.c": "int twice(int x) { return 2 * x; }\n",
    "thrice.c": "int thrice(int x) { return 3 * x; }\n",
    "main.c": '#include <stdio.h>\nint twice(int);\nint thrice(int);\n'
              'int main(void) { printf("%d\\n", twice(thrice(7))); return 0; }\n',
}

ASSEMBLY = {
    "add3.s": "\t.syntax unified\n\t.thumb\n\t.text\n\t.global add3\n\t.type add3, %function\n"
              "add3:\n\tadds r0, r0, #3\n\tbx lr\n",
    "add3.c": '#include <stdio.h>\nint add3(int);\nint main(void) { printf("%d\\n", add3(39)); return 0; }\n',
}


@unittest.skipUnless(os.path.isfile(os.path.join(TREE, "usr", "lib", "tcc", "tcc")),
                     "build/card has no compiler; run ./build.sh card")
class CompilerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.mkdtemp(prefix="pimix-cc-")
        tree = os.path.join(cls.work, "tree")
        shutil.copytree(TREE, tree, symlinks=True)
        src = os.path.join(tree, "src")
        os.makedirs(os.path.join(src, "sbase"))
        for name in ("cat.c", "util.h", "arg.h", "compat.h"):
            shutil.copy(os.path.join(SBASE, name), os.path.join(src, "sbase", name))
        shutil.copy(LIBSBASE, os.path.join(src, "sbase", "libsbase.a"))
        with open(os.path.join(src, "features.c"), "w") as f:
            f.write(FEATURES)
        for name, text in ASSEMBLY.items():
            with open(os.path.join(src, name), "w") as f:
                f.write(text)
        os.makedirs(os.path.join(src, "make"))
        for name, text in MAKE_FILES.items():
            with open(os.path.join(src, "make", name), "w") as f:
                f.write(text)
        cls.card = os.path.join(cls.work, "card.img")
        first, second = cards.partitioned(cls.card, megabytes=128, first_megabytes=40)
        cards.ext2(cls.card, second, tree)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.work, ignore_errors=True)

    def setUp(self):
        self.sim = Simulator(os.environ.get("PIMIX_UF2", os.path.join(BUILD, BOARD.image)),
                             card=self.card, terminal=True, args=("--fast",))
        self.addCleanup(self.sim.close)
        self.sim.expect(PROMPT, timeout=30)

    def command(self, line, timeout=120):
        self.sim.send(line + "\r")
        return self.sim.expect("(?m)" + re.escape(line) + r"\n((?s:.*?))^/\S* # $", timeout=timeout).group(1)

    def test_hello_typed_in(self):
        """A program typed at the terminal is compiled and run, with nothing from the host."""
        self.sim.send("cat > /tmp/hello.c\r")
        for line in ('#include <stdio.h>', '', 'int main(void)', '{',
                     '    printf("hello, world\\n");', '    return 0;', '}'):
            self.sim.send(line + "\r")
        self.sim.send("\x04")
        self.sim.expect(PROMPT)
        self.assertEqual(self.command("cc -o /tmp/hello /tmp/hello.c; echo $?"), "0\n")
        self.assertEqual(self.command("/tmp/hello"), "hello, world\n")

    def test_what_programs_lean_on(self):
        self.assertEqual(self.command("cc -O1 -o /tmp/features /mnt/sd/src/features.c; echo $?"), "0\n")
        self.assertEqual(self.command("/tmp/features; echo $?"),
                         "built 7\nsecond 42 /tmp/features\n123456789012 345 1147797409030816545\n"
                         "2.083 5.00 2500\n-126\nat exit\n3\n")

    def test_a_file_that_is_not_closed(self):
        self.assertEqual(self.command("echo '#include <stdio.h>' > /tmp/w.c; echo 'int main(void) { FILE *f = fopen(\"/tmp/w\", \"w\"); "
                                      "fputs(\"one \", f); fflush(NULL); fputs(\"two\", f); return 0; }' >> /tmp/w.c; "
                                      "cc -o /tmp/w1 /tmp/w.c && /tmp/w1; cat /tmp/w; echo"), "one two\n")

    def test_pieces_and_a_library(self):
        """cc -c makes object files, ar a library of them, and cc links against it."""
        self.command("cd /tmp")
        self.command("printf 'int twice(int x) { return 2 * x; }\\n' > twice.c")
        self.command("printf 'int thrice(int x) { return 3 * x; }\\n' > thrice.c")
        self.command("printf '#include <stdio.h>\\nint twice(int);\\nint thrice(int);\\n"
                     "int main(void) { printf(\"%%d\\\\n\", twice(thrice(7))); return 0; }\\n' > main.c")
        self.assertEqual(self.command("cc -c twice.c thrice.c; echo $?"), "0\n")
        self.assertEqual(self.command("ar rcs libtimes.a twice.o thrice.o; ar t libtimes.a"), "twice.o\nthrice.o\n")
        # q adds at the end even when the name is there; d takes the first of a name out
        self.assertEqual(self.command("cp libtimes.a q.a; ar q q.a twice.o; ar t q.a; ar dv q.a /tmp/twice.o; ar t q.a"),
                         "twice.o\nthrice.o\ntwice.o\nd - twice.o\nthrice.o\ntwice.o\n")
        self.assertEqual(self.command("cc -o times main.c -L. -ltimes && ./times"), "42\n")
        self.assertEqual(self.command("cc -o add3 /mnt/sd/src/add3.c /mnt/sd/src/add3.s && ./add3"), "42\n")
        # a library member that nothing needs is left out
        self.assertEqual(self.command("printf 'int main(void) { return 0; }\\n' > none.c; "
                                      "cc -o none none.c libtimes.a; echo $?"), "0\n")

    def test_what_is_refused(self):
        said = self.command("printf 'int main(void) { return x; }\\n' > /tmp/bad.c; cc -o /tmp/bad /tmp/bad.c; echo $?")
        # the compiler colours its messages for a terminal, as GCC does
        self.assertRegex(re.sub(r"\x1b\[[0-9;]*[mK]", "", said), r"^/tmp/bad\.c:1: error: 'x' undeclared\n(?s:.*)\n1\n$")
        said = self.command("printf 'int gone(void);\\nint main(void) { return gone(); }\\n' > /tmp/gone.c; "
                            "cc -o /tmp/gone /tmp/gone.c; echo $?")
        self.assertEqual(said, "ld: gone is not defined anywhere\n1\n")
        # neither the program nor cc's object file is left behind
        self.assertEqual(self.command("ls /tmp"), "bad.c\ngone.c\n")

    def test_make(self):
        """make builds what is missing, and then only what is older than what it is made from."""
        self.command("cp -R /mnt/sd/src/make /tmp/m; cd /tmp/m")
        said = self.command("make; ./times")
        for line in ("cc -O1 -c main.c", "cc -O1 -c twice.c", "cc -O1 -c thrice.c",
                     "ar rcs libtimes.a twice.o thrice.o", "cc -o times main.o -L. -ltimes"):
            self.assertIn(line + "\n", said)
        self.assertTrue(said.endswith("42\n"), said)
        self.assertNotIn("cc ", self.command("make"))
        said = self.command("sleep 1; touch twice.c; make")
        self.assertIn("cc -O1 -c twice.c\n", said)
        self.assertNotIn("thrice.c", said)
        self.assertIn("cc -o times main.o -L. -ltimes\n", said)
        # -t touches what is out of date, and none of what it is made from
        said = self.command("sleep 1; touch twice.c; make -t; make -q; echo $?")
        self.assertEqual(said, "touch twice.o\ntouch libtimes.a\ntouch times\n0\n")
        self.assertEqual(self.command("make -f nothing; echo $?"), "make: error: nothing: No such file or directory\n1\n")

    def test_rebuilding_cat(self):
        """One of sbase's programs, compiled again here against the library the host built."""
        self.command("cd /mnt/sd/src/sbase")
        said = self.command("cc -std=c99 -D_DEFAULT_SOURCE -D_BSD_SOURCE -D_XOPEN_SOURCE=700 "
                            "-D_NETBSD_SOURCE -D_FILE_OFFSET_BITS=64 -o /tmp/cat cat.c libsbase.a; echo $?",
                            timeout=300)
        self.assertEqual(said, "0\n")
        self.assertEqual(self.command("/tmp/cat /etc/passwd > /tmp/a; cat /etc/passwd > /tmp/b; cmp /tmp/a /tmp/b; echo $?"),
                         "0\n")
        self.assertEqual(self.command("echo through | /tmp/cat - /etc/hostname"),
                         "through\n" + self.command("cat /etc/hostname"))


if __name__ == "__main__":
    unittest.main()
