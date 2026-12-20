"""Types at the shell of the whole system, as someone with a terminal on the USB-C port would."""

import os
import re
import unittest

from simulator import REPO, Simulator

UF2 = os.path.join(REPO, "build", "tests", "system", "system_test.uf2")
STAGE = os.path.join(REPO, "build", "user", "stage")
CASES = os.path.join(REPO, "tests", "sh", "cases")
# the prompt /etc/profile sets: the current directory, then a #
PROMPT = r"^/\S* # $"
# 128 and the number of SIGSEGV, which is how the shell reports a program ended by that signal
SEGV = "139"


class SystemTest(unittest.TestCase):
    def setUp(self):
        self.sim = Simulator(UF2, terminal=True)
        self.addCleanup(self.sim.close)
        try:
            self.sim.expect("(?m)" + PROMPT, timeout=10)
        except AssertionError:
            # the first prompt can have gone by before the terminal was connected
            self.sim.send("\r")
            self.sim.expect("(?m)" + PROMPT, timeout=20)

    def command(self, text, timeout=30):
        """Types a command and returns what it printed, up to the next prompt."""
        self.sim.send(text + "\r")
        match = self.sim.expect("(?m)" + re.escape(text) + r"\n((?s:.*?))" + PROMPT, timeout=timeout)
        return match.group(1)

    def test_pipeline_of_programs(self):
        # the programs staged for the image, and the two this test image adds
        programs = len(os.listdir(os.path.join(STAGE, "bin"))) + 2
        self.assertEqual(self.command("ls /bin | wc -l").split(), [str(programs)])
        self.assertEqual(self.command("echo $0 $HOME $PWD $(hostname)"), "-sh /root /root pimix\n")
        self.assertEqual(self.command("uname -sm"), "Pimix rp2350\n")
        self.assertEqual(self.command("yes | head -n 2; echo $?"), "y\ny\n0\n")
        self.assertEqual(self.command("cd /tmp; pwd"), "/tmp\n")
        self.assertEqual(self.command("seq 1 2000 | sort -rn | sed -n 3p > f; cat f; rm f"), "1998\n")

    def test_library_calls_that_start_a_shell(self):
        self.assertEqual(self.command("calls"), "WRITTEN TO A COMMAND\ncalls: 0 failures\n")

    def test_files_at_start(self):
        expected = {"/": "drwxr-xr-x", "/tmp": "drwxrwxrwt", "/root": "drwx------", "/bin/sh": "-rwxr-xr-x",
                    "/etc/rc": "-rwxr-xr-x", "/etc/passwd": "-rw-r--r--", "/bin/[": "lrwxrwxrwx"}
        listing = self.command("ls -ld " + " ".join(f"'{path}'" for path in expected))
        # the name is the last word of a line, or for a link the one before the arrow
        modes = {line.split(" -> ")[0].split()[-1]: line.split()[0] for line in listing.splitlines()}
        self.assertEqual(modes, expected, listing)
        self.assertEqual(self.command("[ -d /dev ] && /bin/[ -c /dev/console ] && echo yes"), "yes\n")

    def test_shell_cases(self):
        self.command("cd /test/sh")
        for script in sorted(name for name in os.listdir(CASES) if name.endswith(".sh")):
            name = script[:-3]
            with self.subTest(case=name):
                result = self.command(f"sh {name}.sh > /tmp/out 2>&1 < /dev/null; cmp -s /tmp/out {name}.out; echo $?",
                                      timeout=120)
                if result != "0\n":
                    with open(os.path.join(CASES, name + ".out")) as f:
                        self.assertEqual(self.command("cat /tmp/out"), f.read())

    def test_typing(self):
        # what the terminal does with a line before the shell sees it: erase, and end of input
        self.sim.send("ecko\x7f\x7fho typed\r")
        self.sim.expect(r"\ntyped\n")
        self.sim.expect("(?m)" + PROMPT)
        self.sim.send("\x04")
        # init starts another shell when one ends
        self.sim.expect("Welcome to Pimix")
        self.sim.expect("(?m)" + PROMPT)
        self.assertEqual(self.command("exit 3; echo no"), "Welcome to Pimix.\n")
        self.assertEqual(self.command("echo back"), "back\n")

    def test_protection(self):
        """A program is stopped at the kernel's memory and at the end of its own stack."""
        if self.command("crash kernel-read > /dev/null; echo $?") == "0\n":
            self.skipTest("this picocalc-sim does not enforce memory protection")
        for what in ("kernel-read", "kernel-write", "overflow"):
            with self.subTest(what=what):
                result = self.command(f"crash {what}; echo status $?")
                self.assertIn("Segmentation fault", result)
                self.assertTrue(result.endswith(f"status {SEGV}\n"), result)
        self.assertEqual(self.command("echo still here"), "still here\n")


if __name__ == "__main__":
    unittest.main()
