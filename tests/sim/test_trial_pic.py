import os
import unittest

from board import BUILD, needs
from simulator import Simulator

UF2 = os.path.join(BUILD, "trials", "pic", "trial_pic.uf2")


@needs("trials")
class PositionIndependentProgramsTest(unittest.TestCase):
    def test_every_run_passes(self):
        with Simulator(uf2=UF2) as sim:
            runs = int(sim.expect(r"trial: (\d+) runs, 0 failed", timeout=30).group(1))
            self.assertNotIn("FAIL", sim.output)
            # 15 runs, or 18 when the program compiled by tcc is part of the build
            self.assertIn(runs, (15, 18))
            self.assertEqual(sim.output.count("passed 15 failed 0"), runs - 6)
            self.assertEqual(sim.output.count("passed 10 failed 0"), 6)


if __name__ == "__main__":
    unittest.main()
