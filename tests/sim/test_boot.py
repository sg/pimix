import unittest

from simulator import Simulator


class BootTest(unittest.TestCase):
    def test_banner(self):
        with Simulator() as sim:
            sim.expect(r"Pimix \S+")
            sim.expect(r"cpu: RP2350 A[234] at 150 MHz")
            sim.expect(r"flash: quad read, command eb, 75 MHz")
            sim.expect(r"psram: 8192 KB")
            sim.expect(r"sram: \d+ KB for the kernel heap")


if __name__ == "__main__":
    unittest.main()
