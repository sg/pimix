"""Phase 1 of PLAN.md: the kernel core under load, and its reports of faults.

PIMIX_SOAK_SECONDS sets how long the load runs, in seconds of the simulated machine's time.
The phase asks for an hour: PIMIX_SOAK_SECONDS=3600, which takes a few minutes.
"""

import os
import unittest

from simulator import REPO, Simulator

UF2 = os.path.join(REPO, "build", "tests", "kernel", "kernel_test.uf2")
SOAK_SECONDS = int(os.environ.get("PIMIX_SOAK_SECONDS", "20"))


class KernelTest(unittest.TestCase):
    def test_soak(self):
        with Simulator(uf2=UF2) as sim:
            sim.expect(r"first checks: 0 failures")
            # the wait ends at the first failure, not when the time for the whole run is up
            found = sim.expect(rf"soak: {SOAK_SECONDS} s, 0 failures|FAIL.*|fault:.*",
                               timeout=30 + SOAK_SECONDS)
            self.assertTrue(found.group().startswith("soak:"), sim.output[-2000:])
            self.assertNotIn("FAIL", sim.output)
            self.assertNotIn("fault:", sim.output)

    def victim(self, command, *patterns):
        """Send a command that makes a task do something fatal, and check the report."""
        with Simulator(uf2=UF2) as sim:
            sim.expect(r"soak: 1 s, 0 failures")
            sim.send(command)
            for pattern in patterns:
                sim.expect(pattern, panic_ok=True)
            self.assertNotIn("FAIL", sim.output)

    def test_undefined_instruction(self):
        self.victim("u", r"fault: UsageFault, undefined instruction", r"task \d+ \(victim\)\n",
                    r"pc  1[0-9a-f]{7} lr  [0-9a-f]{8} sp  20[0-9a-f]{6}", r"r12 [0-9a-f]{8}",
                    r"backtrace:", r"panic: fault in the kernel")

    def test_division_by_zero(self):
        self.victim("z", r"fault: UsageFault, division by zero", r"task \d+ \(victim\)", r"panic: fault")

    def test_wild_write(self):
        self.victim("w", r"fault: BusFault, access to an address with nothing there", r"task \d+ \(victim\)",
                    r"address 30000000", r"panic: fault")

    def test_stack_overflow(self):
        # the board's processor faults at the stack limit; the simulator has no stack limit,
        # and there the kernel's own check at the next context switch reports it
        self.victim("o", r"stack overflow", r"victim")

    def test_panic(self):
        self.victim("p", r"panic: asked for by the test", r"backtrace:( 1[0-9a-f]{7})+")

    def test_task_list(self):
        with Simulator(uf2=UF2) as sim:
            sim.expect(r"soak: 1 s, 0 failures")
            sim.send("t")
            sim.expect(r"tasks:  id pri state")
            sim.expect(r"\d+ +4 \S+ +\d+ +\d+ +\d+ idle")
            sim.expect(r"\d+ +1 run +\d+ +\d+ +\d+ commands")
            sim.expect(r"soak: 3 s, 0 failures")


if __name__ == "__main__":
    unittest.main()
