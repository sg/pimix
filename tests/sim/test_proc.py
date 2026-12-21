"""Phase 2 of PLAN.md: programs run as processes, make system calls, and die alone when they
fault.

PIMIX_PROC_PASSES sets how many times the firmware's whole set of programs is run.
"""

import os
import re
import unittest

from simulator import REPO, Simulator

UF2 = os.path.join(REPO, "build", "tests", "proc", "proc_test.uf2")
PASSES = int(os.environ.get("PIMIX_PROC_PASSES", "3"))


# A wild access by a program is stopped by memory protection where there is some, and
# otherwise by there being nothing at the address.
REFUSED = r"(BusFault|MemManage), (access to|instruction fetch from) an? (address with nothing there|protected address)"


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
            self.assertRegex(out, rf"pid \d+ \(crash\) killed: {REFUSED}, pc 1[0-9a-f]{{7}}, address 30000000")
            self.assertRegex(out, rf"pid \d+ \(crash\) killed: {REFUSED}, pc 30000000")
            self.assertRegex(out, r"pid \d+ \(crash\) killed: UsageFault, .*undefined instruction")
            self.assertRegex(out, r"pid \d+ \(crash\) killed: UsageFault, .*division by zero")
            self.assertNotIn("crash: still running after \"write\"", out)
            # one system call made with a stack pointer gone astray is one process killed, by the
            # kernel's check, by the MPU, or where there is no memory by the bus as the frame is saved
            self.assertEqual(len(re.findall(r"pid \d+ \(crash\) killed: (system call with its stack|MemManage, "
                                            r"protected address while saving registers|BusFault, bus error while "
                                            r"saving registers on the stack)", out)), PASSES, out[-3000:])

            # the programs that test files and start other programs, run from the boot archive
            self.assertIn("files: 0 failures", out)
            self.assertIn("spawn: 0 failures", out)
            self.assertRegex(out, r"hello: pid \d+, parent \d+, 1 arguments, called renamed")

    def test_protection(self):
        """A program is stopped at the kernel's memory and at the end of its own stack."""
        # picocalc-sim enforces memory protection only when asked, as it slows Pimix's processes
        with Simulator(uf2=UF2, args=("--protection",)) as sim:
            sim.expect(r"proc: pass 1, \d+ failures|FAIL.*|fault:.*", timeout=35)
            # an older picocalc-sim enforces neither, and the firmware says so
            if "kernel memory is NOT protected" in sim.output:
                self.skipTest("this picocalc-sim does not enforce memory protection")
            self.assertRegex(sim.output, r"pid \d+ \(crash\) killed: MemManage, access to a protected address, "
                                         r"pc 1[0-9a-f]{7}, address 20000000")
            self.assertNotIn("crash: read kernel memory", sim.output)
            sim.send("o")
            sim.expect(r"pid \d+ \(crash\) killed: UsageFault, stack overflow")
            sim.expect(r"stack overflow test: status 0xb")
            sim.send("k")
            sim.expect(r"pid \d+ \(crash\) killed: MemManage, access to a protected address, pc 1[0-9a-f]{7}, "
                       r"address 20000000")
            sim.expect(r"kernel write test: status 0xb")
            self.assertNotIn("FAIL", sim.output)
            self.assertNotIn("crash: wrote kernel memory", sim.output)


if __name__ == "__main__":
    unittest.main()
