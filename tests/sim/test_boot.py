import re
import unittest

from board import BOARD
from simulator import Simulator


class BootTest(unittest.TestCase):
    def test_banner(self):
        with Simulator() as sim:
            sim.expect(r"Pimix \S+")
            sim.expect(r"cpu: RP2350 A[234] at 150 MHz")
            sim.expect(r"flash: quad read, command eb, 75 MHz")
            sim.expect(BOARD.memory_line)
            sim.expect(r"sram: \d+ KB for the kernel heap")
            sim.expect(re.escape(BOARD.greeting.strip().split("\n")[0]))

    def test_shell(self):
        with Simulator(terminal=True, args=("--fast",)) as sim:
            # each line of what comes before the prompt is one the system is meant to say
            shown = sim.expect(r"(?ms)^keyboard controller: firmware [^\n]*\n(.*)^/root # $", timeout=20).group(1)
            self.assertEqual(shown, BOARD.greeting)
            sim.send("echo $((6 * 7))\r")
            sim.expect(r"(?m)^42$")


if __name__ == "__main__":
    unittest.main()
