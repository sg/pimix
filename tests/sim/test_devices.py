"""The devices that are files: the header's pins, the converter, the clock and the rest."""

import os
import re
import time
import unittest

from simulator import UF2, Simulator

# to be searched for with (?m)
PROMPT = r"^/\S* # $"


class DeviceCase(unittest.TestCase):
    def setUp(self):
        # --fast for the reason given in test_system.py; the keyboard for its script commands
        self.sim = Simulator(UF2, terminal=True, keyboard=True, args=("--fast",))
        self.addCleanup(self.sim.close)
        self.sim.expect("(?m)" + PROMPT, timeout=20)

    def command(self, text, timeout=30):
        self.sim.send(text + "\r")
        match = self.sim.expect("(?m)" + re.escape(text) + r"\n((?s:.*?))" + PROMPT, timeout=timeout)
        return match.group(1)

    def drive(self, pin, level):
        """Has the simulator drive a pin from outside, or skips the test if it cannot."""
        self.sim.script(f"pin {pin} {level}")
        deadline = time.monotonic() + 3
        while self.command(f"gpio {pin}") != f"{level}\n":
            if time.monotonic() > deadline:
                self.skipTest("this picocalc-sim cannot drive a pin")
            time.sleep(0.05)


class PinTest(DeviceCase):
    def test_setting_and_reading(self):
        self.assertEqual(self.command("ls /dev/gpio"), "2\n21\n28\n3\n4\n5\n")
        self.assertEqual(self.command("gpio | tail -n 1; grep -c gpio /proc/pins"), " 28  -\n0\n")
        # a pin with nothing on it follows its pull
        self.assertEqual(self.command("gpio 28 up; gpio 28; cat /dev/gpio/28; gpio 28 down; gpio 28"), "1\n1\n0\n")
        self.assertEqual(self.command("echo 1 > /dev/gpio/4; cat /dev/gpio/4; echo 0 > /dev/gpio/4; cat /dev/gpio/4"), "1\n0\n")
        # it stays as it was set, and is the driver's own until it is a plain input again
        self.assertEqual(self.command("gpio"),
                         "PIN  SET   LEVEL\n  2  -\n  3  -\n  4  out   0\n  5  -\n 21  -\n 28  down  0\n")
        self.assertEqual(self.command("grep gpio /proc/pins"), "4 gpio\n28 gpio\n")
        self.assertEqual(self.command("gpio 4 in; gpio 28 in; grep -c gpio /proc/pins"), "0\n")
        self.assertEqual(self.command("gpio 7"), "gpio: pin 7: not a pin of the header\n")
        self.assertIn("Invalid argument", self.command("echo sideways > /dev/gpio/4"))

        # a script that blinks one pin and reads another
        self.assertEqual(self.command("echo up > /dev/gpio/5; for i in 1 2 3; do echo 1 > /dev/gpio/4; "
                                      "echo 0 > /dev/gpio/4; done; read level < /dev/gpio/5; echo $level"), "1\n")

    def test_a_pin_driven_from_outside(self):
        self.drive(28, 1)
        self.drive(28, 0)
        # the time runs out, with nothing printed
        self.assertEqual(self.command("gpio 28 wait rise 0.2; echo $?"), "1\n")
        self.sim.send("gpio 28 wait rise\r")
        time.sleep(0.2)
        self.sim.script("pin 28 1")
        self.sim.expect("(?m)" + r"gpio 28 wait rise\n1\n" + PROMPT)
        # a change the other way is not what is waited for
        self.sim.send("gpio 28 wait rise 60\r")
        time.sleep(0.2)
        self.sim.script("pin 28 0")
        time.sleep(0.2)
        self.sim.script("pin 28 1")
        self.sim.expect("(?m)" + r"gpio 28 wait rise 60\n1\n" + PROMPT)
        self.sim.send("gpio 28 wait change\r")
        time.sleep(0.2)
        self.sim.script("pin 28 0")
        self.sim.expect("(?m)" + r"gpio 28 wait change\n0\n" + PROMPT)
        # Ctrl-C ends a wait
        self.sim.send("gpio 28 wait fall\r")
        time.sleep(0.2)
        self.sim.send("\x03")
        self.sim.expect("(?m)" + PROMPT)
        self.assertEqual(self.command("echo $?"), "130\n")


if __name__ == "__main__":
    unittest.main()
