"""The devices that are files: the header's pins, the converter, the clock and the rest."""

import calendar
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


class ChipTest(DeviceCase):
    def test_the_converter(self):
        self.assertEqual(self.command("ls /dev/adc"), "2\ntemp\nvsys\n")
        # the supply in millivolts, and the chip's temperature in degrees
        self.assertRegex(self.command("cat /dev/adc/vsys"), r"^(49|50)\d\d\n$")
        # A picocalc-sim without the fix on its protection branch has the sensor on the channel
        # it has in the smaller chip, and reads 0 V here, which would be 437 degrees.
        if (temperature := self.command("cat /dev/adc/temp")) != "437.2\n":
            self.assertRegex(temperature, r"^2\d\.\d\n$")
        self.assertEqual(self.command("cat /dev/adc/2"), "0\n")
        # the header's pin 28 is wired to GPIO42 as well, which is the converter's own pin
        self.drive(28, 1)
        self.sim.script("pin 42 1")
        deadline = time.monotonic() + 3
        while (reading := self.command("cat /dev/adc/2")) == "0\n" and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertRegex(reading, r"^329\d\n$")

    def test_random_numbers(self):
        first = self.command("dd if=/dev/urandom bs=16 count=1 2>/dev/null | od -t x1 | head -n 1")
        second = self.command("dd if=/dev/random bs=16 count=1 2>/dev/null | od -t x1 | head -n 1")
        self.assertRegex(first, r"^0000000( +[0-9a-f]{1,2}){16}\n$")
        self.assertNotEqual(first, second)
        self.assertEqual(self.command("dd if=/dev/urandom bs=1000 count=50 2>/dev/null | wc -c"), "50000\n")

    def test_the_clock_is_kept_through_a_restart(self):
        self.assertRegex(self.command("date"), r" 2026\n$")
        set_to = calendar.timegm((2031, 6, 15, 12, 0, 0))
        self.assertEqual(self.command("date 061512002031; cat /dev/rtc | cut -c 1-8"), f"{set_to // 100}\n")
        self.sim.send("reboot\r")
        self.sim.expect(r"The system is going down\.\n+Restarting\.\n")
        self.sim.expect(r"(?m)Pimix \S+\n(?s:.*?)" + PROMPT, timeout=20)
        now = self.command("date")
        # A picocalc-sim without the fix on its protection branch takes the time only from the
        # last of the four registers the SDK writes it to.
        if now.endswith(" 2026\n"):
            self.skipTest("this picocalc-sim does not keep the time that was set")
        self.assertRegex(now, r"^Sun Jun 15 12:0\d:\d\d GMT 2031\n$")
        # the clock as a file: seconds since 1970
        self.assertEqual(self.command("echo 1800000000 > /dev/rtc; date | cut -c 1-13,20-"), "Fri Jan 15 08 GMT 2027\n")

    def test_the_watchdog(self):
        # written to and then let go of in good order
        self.assertEqual(self.command("echo keep > /dev/watchdog; printf V > /dev/watchdog; sleep 20; echo still here"),
                         "watchdog: closed while running; the machine restarts in 8 seconds unless it is written to\nstill here\n")
        # written to and then left
        self.sim.send("echo keep > /dev/watchdog; sleep 20; echo still here\r")
        self.sim.expect(r"(?m)^Pimix \S+\n(?s:.*?)" + PROMPT, timeout=30)
        self.assertNotIn("still here\n", self.sim.output.split("sleep 20; echo still here")[-1])


class ScreenTest(DeviceCase):
    def test_pixels(self):
        # two rows of red, low byte first, and one of green
        self.command("i=0; while [ $i -lt 320 ]; do printf '\\000\\370'; i=$((i+1)); done > /tmp/red")
        self.command("i=0; while [ $i -lt 320 ]; do printf '\\340\\007'; i=$((i+1)); done > /tmp/green")
        before = self.sim.screen()
        self.assertRegex(before.text, r"\S")

        # the screen is the program's for as long as it has the device open
        self.command("(cat /tmp/red /tmp/red; sleep 20000000) > /dev/fb0 &")
        self.command("dd if=/tmp/green of=/dev/fb0 bs=640 seek=100 2>/dev/null")
        # what is written to a terminal meanwhile is kept for later
        self.command("echo behind the picture > /dev/tty0")
        deadline = time.monotonic() + 10
        while (screen := self.sim.screen()).pixels[100][319] == (0, 0, 0) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(screen.pixels[2], [(0, 0, 0)] * 320)
        self.assertEqual(screen.pixels[100][0], screen.pixels[100][319])
        self.assertNotEqual(screen.pixels[100][0], screen.pixels[0][0])
        self.assertEqual(screen.pixels[0], screen.pixels[1])
        # A picocalc-sim without the fix on its protection branch shows the wrong colours.
        if before.colours(0, 1)[1] != (173, 182, 107):
            self.assertEqual(screen.pixels[0], [(255, 0, 0)] * 320)
            self.assertEqual(screen.pixels[100], [(0, 255, 0)] * 320)
        self.assertEqual(sum(row != [(0, 0, 0)] * 320 for row in screen.pixels), 3)

        # what was written can be read back, and the size is that of the whole screen
        self.assertEqual(self.command("dd if=/dev/fb0 bs=640 skip=100 count=1 2>/dev/null | cmp - /tmp/green; echo $?"), "0\n")
        self.command("dd if=/dev/zero of=/tmp/black bs=640 count=1 2>/dev/null")
        self.assertEqual(self.command("dd if=/dev/fb0 bs=640 skip=99 count=1 2>/dev/null | cmp - /tmp/black; echo $?"), "0\n")
        self.assertEqual(self.command("wc -c < /dev/fb0"), "204800\n")

        # the terminals have the screen again when the last program closes the device
        self.command("kill %1")
        deadline = time.monotonic() + 10
        while "behind the picture" not in (after := self.sim.screen()).text and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(after.text, before.text + " behind the picture")


if __name__ == "__main__":
    unittest.main()
