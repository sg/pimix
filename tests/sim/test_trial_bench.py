import os
import unittest

from board import BUILD, needs
from simulator import Simulator

UF2 = os.path.join(BUILD, "trials", "bench", "trial_bench.uf2")


@needs("trials")
class BenchTest(unittest.TestCase):
    def test_runs_to_the_end(self):
        # the timings are the simulator's model; this only checks that the firmware gets
        # through every measurement
        with Simulator(uf2=UF2) as sim:
            sim.expect(r"bench: done", timeout=120)
            self.assertIn("keyboard controller battery", sim.output)


if __name__ == "__main__":
    unittest.main()
