"""Phase 2 of PLAN.md: programs run as processes, make system calls, and die alone when they
fault.

PIMIX_PROC_PASSES sets how many times the firmware's whole set of programs is run.
"""

import os
import unittest

from simulator import REPO, Simulator

UF2 = os.path.join(REPO, "build", "tests", "proc", "proc_test.uf2")
PASSES = int(os.environ.get("PIMIX_PROC_PASSES", "3"))


class ProcessTest(unittest.TestCase):
    def test_programs(self):
        with Simulator(uf2=UF2) as sim:
            found = sim.expect(rf"proc: pass {PASSES}, \d+ failures|FAIL.*|fault:.*", timeout=30 + 5 * PASSES)
            self.assertEqual(found.group(), f"proc: pass {PASSES}, 0 failures", sim.output[-3000:])
            out = sim.output
            self.assertNotIn("FAIL", out)
            self.assertNotIn("fault:", out)

            # what each program printed, and what the kernel said of those it stopped
            self.assertRegex(out, r"hello: pid \d+, parent 0, 1 arguments, called hello")
            self.assertIn("args: 0 failures", out)
            self.assertIn("heap: 0 failures", out)
            for seed in "1234":
                self.assertIn(f"regs {seed}: 6 rounds, 0 registers changed", out)
            self.assertRegex(out, r"pid \d+ \(crash\) killed: BusFault, access to an address with nothing there, "
                                  r"pc 1[0-9a-f]{7}, address 30000000")
            self.assertRegex(out, r"pid \d+ \(crash\) killed: BusFault, instruction fetch from an address with "
                                  r"nothing there, pc 30000000")
            self.assertRegex(out, r"pid \d+ \(crash\) killed: UsageFault, .*undefined instruction")
            self.assertRegex(out, r"pid \d+ \(crash\) killed: UsageFault, .*division by zero")
            self.assertNotIn("crash: still running after \"write\"", out)

            # the programs that test files and start other programs, run from the boot archive
            self.assertIn("files: 0 failures", out)
            self.assertIn("spawn: 0 failures", out)
            self.assertRegex(out, r"hello: pid \d+, parent \d+, 1 arguments, called renamed")


if __name__ == "__main__":
    unittest.main()
