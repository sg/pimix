"""The devices that are files: the header's pins, the converter, the clock and the rest."""

import calendar
import io
import os
import re
import shutil
import socket
import struct
import tempfile
import time
import unittest
import wave

import cards
from board import BOARD, NAME as BOARD_NAME, REPO, needs
from simulator import UF2, Simulator

# to be searched for with (?m)
PROMPT = r"^/\S* # $"


class DeviceCase(unittest.TestCase):
    # what picocalc-sim is started with besides the options every test here needs
    ARGS = ()

    def setUp(self):
        # --fast for the reason given in test_system.py; the keyboard for its script commands
        self.start()

    def start(self, card=None):
        self.sim = Simulator(UF2, terminal=True, keyboard=True, card=card, args=("--fast",) + tuple(self.ARGS))
        self.addCleanup(self.sim.close)
        self.sim.expect("(?m)" + PROMPT, timeout=20)

    def free_pins(self):
        """Has /tmp leave the mainboard's PSRAM, if it is there, which gives up its pins."""
        if BOARD.tmp_on_ram0:
            self.assertEqual(self.command("umount /tmp"), "")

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
        self.free_pins()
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

    def test_square_waves(self):
        self.free_pins()
        self.assertEqual(self.command("ls /dev/pwm"), "2\n21\n28\n3\n4\n5\n")
        self.assertEqual(self.command("cat /dev/pwm/2; echo 1000 25 > /dev/pwm/2; cat /dev/pwm/2"), "off\n1000 25\n")
        # the pin is this driver's until it is told to stop
        self.assertEqual(self.command("grep pwm /proc/pins; gpio 2"), "2 pwm\ngpio: pin 2: in use for something else\n")
        # pin 3 is the other output of the same counter, which has one frequency
        self.assertIn("busy", self.command("echo 2000 > /dev/pwm/3"))
        self.assertEqual(self.command("echo 1000 75 > /dev/pwm/3; cat /dev/pwm/3"), "1000 75\n")
        # pins 5 and 21 are the same output
        self.assertIn("busy", self.command("echo 500 > /dev/pwm/21; echo 500 > /dev/pwm/5"))
        self.assertEqual(self.command("echo off > /dev/pwm/21; echo 500 > /dev/pwm/5; cat /dev/pwm/5"), "500 50\n")
        for wrong in ("5", "2000000", "1000 101", "fast"):
            self.assertIn("Invalid argument", self.command(f"echo {wrong} > /dev/pwm/28"))
        # a pin that is something else's cannot be made a wave
        self.assertIn("busy", self.command("gpio 28 up; echo 1000 > /dev/pwm/28"))
        self.assertEqual(self.command("for pin in 2 3 5; do echo off > /dev/pwm/$pin; done; gpio 28 in; "
                                      "grep -c -E 'pwm|gpio' /proc/pins; gpio 2"), "0\n0\n")

    def test_the_i2c_bus(self):
        # nothing is on the bus, so nothing answers
        self.assertEqual(self.command("i2c scan; echo $?"), "i2c: no device answers at any address\n1\n")
        self.assertEqual(self.command("i2c read 0x50 4; i2c get 0x1f 0; i2c write 32 1 2 3; i2c -s 400000 read 0x50 1"),
                         "i2c: no device answers at 0x50\ni2c: no device answers at 0x1f\n"
                         "i2c: no device answers at 0x20\ni2c: no device answers at 0x50\n")
        self.assertEqual(self.command("i2c read 3 1; echo $?"), "i2c: 3: not a number from 8 to 119\n2\n")
        # the bus has its two pins only while a program has it open
        self.assertEqual(self.command("grep -c i2c /proc/pins"), "0\n")
        self.assertEqual(self.command("gpio 4 up; i2c scan; gpio 4 in"), "i2c: pins 4 and 5 are in use: see /proc/pins\n")
        self.assertRegex(self.command("sleep 20000000 < /dev/i2c0 & grep i2c /proc/pins; gpio 5; kill %1; wait"),
                         r"^\[1\] \d+\n4 i2c0\n5 i2c0\ngpio: pin 5: in use for something else\n$")
        self.assertEqual(self.command("gpio 5"), "1\n")
        self.command("gpio 5 in")



class FirstChipTest(DeviceCase):
    """The A2, the first RP2350, is on some Pico Plus 2 W boards."""
    ARGS = ("--rp2350-rom", "A2")

    def test_a_pulled_down_pin(self):
        # erratum E9 keeps a pin that was high from falling to its pull-down while its input
        # buffer is on, so the driver has the buffer on only while it reads the pin
        self.assertEqual(self.command("gpio 28 up; gpio 28; gpio 28 down; gpio 28"), "1\n0\n")
        self.drive(28, 1)
        self.sim.script("pin 28 z")
        self.assertEqual(self.command("gpio 28"), "0\n")
        # With the buffer off there are no edge interrupts, and a wait looks at the pin each tick.
        # The pin changes once the shell has taken the line and gpio has had time to start, which
        # in the first second can take a quarter of one while the other terminals' shells start.
        self.sim.send("gpio 28 wait rise\r")
        self.sim.expect(r"gpio 28 wait rise\n")
        time.sleep(0.5)
        self.sim.script("pin 28 1")
        self.sim.expect(r"(?m)\A1\n" + PROMPT)
        self.sim.send("gpio 28 wait fall\r")
        self.sim.expect(r"gpio 28 wait fall\n")
        time.sleep(0.5)
        self.sim.script("pin 28 z")
        self.sim.expect(r"(?m)\A0\n" + PROMPT)

class ChipTest(DeviceCase):
    def test_the_converter(self):
        self.assertEqual(self.command("ls /dev/adc"), "2\ntemp\nvsys\n" if BOARD.supply_voltage else "2\ntemp\n")
        if BOARD.supply_voltage:
            # in millivolts
            self.assertRegex(self.command("cat /dev/adc/vsys"), r"^(49|50)\d\d\n$")
        # An older picocalc-sim has the sensor on the channel it has in the smaller chip, and reads
        # 0 V here, which would be 437 degrees.
        if (temperature := self.command("cat /dev/adc/temp")) != "437.2\n":
            self.assertRegex(temperature, r"^2\d\.\d\n$")
        self.assertEqual(self.command("cat /dev/adc/2"), "0\n")
        self.drive(28, 1)
        if BOARD.adc_pin != 28:
            # the header's pin 28 is wired to the converter's own pin as well
            self.sim.script(f"pin {BOARD.adc_pin} 1")
        deadline = time.monotonic() + 3
        while (reading := self.command("cat /dev/adc/2")) == "0\n" and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertRegex(reading, r"^329\d\n$")

    def test_the_lights_and_the_battery(self):
        # the simulator starts the light at 255, and the controller's firmware 1.6 rounds levels to steps
        self.assertEqual(self.command("backlight; backlight 96; backlight; cat /dev/backlight"), "255\n96\n96\n")
        self.assertEqual(self.command("backlight -k 64; backlight -k; backlight 300; echo $?"),
                         "64\nusage: backlight [-k] [LEVEL]      LEVEL is 0 to 255\n2\n")
        self.assertRegex(self.command("battery"), r"^battery: \d+%, (dis)?charging\n" +
                         (r"supply:  (4\.9|5\.0)\d V\n$" if BOARD.supply_voltage else "$"))

    @needs("button")
    def test_the_button(self):
        self.assertEqual(self.command("cat /dev/button"), "0\n")
        # the switch joins the pin to ground
        self.sim.script("pin 45 0")
        deadline = time.monotonic() + 3
        while (pressed := self.command("cat /dev/button")) == "0\n" and time.monotonic() < deadline:
            time.sleep(0.05)
        if pressed == "0\n":
            self.skipTest("this picocalc-sim cannot drive a pin")
        self.assertEqual(pressed, "1\n")
        self.sim.script("pin 45 z")
        deadline = time.monotonic() + 3
        while (pressed := self.command("cat /dev/button")) == "1\n" and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(pressed, "0\n")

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
        # An older picocalc-sim takes the time only from the last of the four registers the SDK
        # writes it to.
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
        # An older picocalc-sim shows the wrong colours.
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

    def test_keys_as_they_are_pressed_and_let_go(self):
        before = self.sim.expect_screen(r"(?m)^/\S* #$").text
        self.sim.send("dd if=/dev/kbd bs=2 count=4 2>/dev/null | od -A n -t x1\r")
        time.sleep(0.3)
        self.sim.key("a")
        self.sim.key("shift+b")
        # each key is pressed (1) and let go (3), and Shift is a key like any other
        events = self.sim.expect(r"(?m)od -A n -t x1\n((?s:.*?))" + PROMPT).group(1).split()
        self.assertEqual(events[:4], ["1", "61", "3", "61"], events)
        self.assertEqual(events[4], "1", events)
        self.assertIn(events[5], ("a2", "a3"), events)
        # none of it was typed at the terminal, as keys are again once the device is closed
        self.assertEqual(self.sim.screen().text, before)
        self.sim.type("echo typed\n")
        self.sim.expect_screen(r"(?m)^typed$")


@unittest.skipUnless(BOARD.tmp_on_ram0, "/tmp is in the memory that programs share")
class TmpOnRamDiskTest(DeviceCase):
    def test_tmp(self):
        self.assertRegex(self.command("ls -la /tmp; df /tmp | tail -n 1"),
                         r"\Adrwxrwxrwt .* \.\ndrwx.* \.\.\n/dev/ram0 +7\d{3} +\d +7\d{3} +1% /tmp\n\Z")
        self.assertEqual(self.command("grep ram0 /proc/pins; echo a > /tmp/a; dd if=/dev/zero of=/dev/ram0 2>&1"),
                         "2 ram0\n3 ram0\n20 ram0\n21 ram0\ndd: open /dev/ram0: Device or resource busy\n")
        # it starts empty each time, though the chip keeps what it holds through a restart
        self.sim.send("reboot\r")
        self.sim.expect(r"Restarting\.\n")
        self.sim.expect(r"(?m)Pimix \S+\n(?s:.*?)" + PROMPT, timeout=20)
        self.assertEqual(self.command("ls /tmp; grep -c ram0 /proc/pins"), "4\n")

    def test_giving_up_the_pins(self):
        self.command("seq 1 100 > /dev/tty0")
        self.sim.key("ctrl+up")
        self.sim.expect_screen(r"\A61\n")
        # what had scrolled off the screen goes with the chip, and is not to be scrolled back to
        self.assertEqual(self.command("umount /tmp; grep ram0 /proc/pins; seq 101 102 > /dev/tty0"), "20 ram0\n")
        self.sim.expect_screen(r"\A64\n(?s:.*)\n102\n?\Z")
        self.sim.key("ctrl+up")
        time.sleep(0.3)
        self.assertEqual(self.sim.screen().lines[0], "64")
        # there is neither while something else has one of the pins, and the start says so
        self.assertEqual(self.command("gpio 2 up; dd if=/dev/zero of=/dev/fb0 bs=640 count=1 2>&1"),
                         "dd: open /dev/fb0: Device or resource busy\n")
        self.assertIn("/dev/ram0 cannot be used: /tmp is in the memory that programs share\n", self.command("sh /etc/rc"))
        self.assertEqual(self.command("echo kept > /tmp/a; cat /tmp/a; rm /tmp/a; gpio 2 in; sh /etc/rc; grep -c ram0 /proc/pins"),
                         "kept\n4\n")
        self.command("seq 1 100 > /dev/tty0")
        self.sim.key("ctrl+up")
        self.sim.expect_screen(r"\A61\n")
        self.sim.close()
        self.assertNotIn("PSRAM:", self.sim.log)


class RamDiskTest(DeviceCase):
    def setUp(self):
        card = None
        if BOARD.tmp_on_ram0:
            # a card with an /etc of its own can leave the chip, and its pins, to other uses
            work = tempfile.mkdtemp(prefix="pimix-ram0-")
            self.addCleanup(shutil.rmtree, work)
            card, etc = os.path.join(work, "card.img"), os.path.join(work, "tree", "etc")
            for root in ("user", os.path.join("boards", BOARD_NAME)):
                shutil.copytree(os.path.join(REPO, root, "root", "etc"), etc, dirs_exist_ok=True)
            with open(os.path.join(etc, "fstab")) as f:
                lines = f.read()
            with open(os.path.join(etc, "fstab"), "w") as f:
                f.write(lines.replace("\n/dev/ram0 ", "\n#/dev/ram0 "))
            cards.ext2(card, cards.partitioned(card)[1], os.path.dirname(etc))
        self.start(card)
        # the disk is all of the chip but what the kernel has kept
        self.last = BOARD.ram0_sectors - 1

    def test_the_psram_on_the_mainboard(self):
        # the chip's select line is the driver's always, and the rest only while it is in use
        self.assertEqual(self.command("grep ram0 /proc/pins"), "20 ram0\n")
        self.command("dd if=/dev/urandom of=/tmp/r bs=512 count=64 2>/dev/null")
        self.assertEqual(self.command("dd if=/tmp/r of=/dev/ram0 bs=512 seek=8 2>/dev/null; "
                                      "dd if=/dev/ram0 bs=512 skip=8 count=64 2>/dev/null | cmp - /tmp/r; echo $?"), "0\n")
        # all of it, the last sector included
        self.assertEqual(self.command(f"dd if=/tmp/r of=/dev/ram0 bs=512 seek={self.last} count=1 2>/dev/null; "
                                      f"dd if=/dev/ram0 bs=512 skip={self.last} 2>/dev/null | cmp - /tmp/r"),
                         "cmp: EOF on <stdin>\n")
        self.assertEqual(self.command("grep ram0 /proc/pins"), "20 ram0\n")

        self.assertEqual(self.command("mkfs.ext2 -q /dev/ram0; mount /dev/ram0 /mnt/ram; grep ram0 /proc/mounts"),
                         "/dev/ram0 /mnt/ram ext2 rw 0 0\n")
        self.assertEqual(self.command("grep ram0 /proc/pins"), "2 ram0\n3 ram0\n20 ram0\n21 ram0\n")
        self.assertEqual(self.command("gpio 2; echo 1000 > /dev/pwm/3"),
                         "gpio: pin 2: in use for something else\n-sh: write error: Device or resource busy\n")
        # the chip's other two data pins are not needed, so the I2C bus can be used meanwhile
        self.assertEqual(self.command("i2c scan"), "i2c: no device answers at any address\n")
        self.assertEqual(self.command("cp /bin/sh /tmp/r /mnt/ram; sync; cmp /bin/sh /mnt/ram/sh; cmp /tmp/r /mnt/ram/r; echo $?"),
                         "0\n")
        self.command("cp /tmp/r /tmp/kept")

        # it cannot be mounted while something else has one of its pins
        self.assertEqual(self.command("umount /mnt/ram; grep ram0 /proc/pins; gpio 2 up"), "20 ram0\n")
        self.assertEqual(self.command("mount /dev/ram0 /mnt/ram; gpio 2 in"),
                         "mount: /dev/ram0 on /mnt/ram: Device or resource busy\n")
        self.assertRegex(self.command("fsck.ext2 -f -n /dev/ram0 | tail -n 1"), rf"^/dev/ram0: 13/\d+ files, \d+/{BOARD.ram0_sectors // 2} blocks\n$")

        # what it holds is still there after a restart
        self.command("cksum < /bin/sh > /tmp/sum; cat /tmp/sum")
        want = self.command("cat /tmp/sum")
        self.sim.send("reboot\r")
        self.sim.expect(r"The system is going down\.\n+Restarting\.\n")
        self.sim.expect(r"(?m)Pimix \S+\n(?s:.*?)" + PROMPT, timeout=20)
        self.assertEqual(self.command("mount /dev/ram0 /mnt/ram; cksum < /mnt/ram/sh"), want)
        self.assertEqual(self.command("ls /mnt/ram"), "lost+found\nr\nsh\n")

        # nothing was done that the chip's data sheet forbids, which picocalc-sim would have said
        self.sim.close()
        self.assertNotIn("PSRAM:", self.sim.log)


class SerialTest(DeviceCase):
    def setUp(self):
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            self.port = probe.getsockname()[1]
        self.ARGS = ("--uart1-tcp", str(self.port))
        super().setUp()

    def test_the_port_on_the_header(self):
        far = socket.create_connection(("127.0.0.1", self.port), timeout=10)
        self.addCleanup(far.close)

        def received(count):
            data = b""
            while len(data) < count:
                data += far.recv(count - len(data))
            return data

        # the port has its two pins only while a program has it open
        self.assertEqual(self.command("grep -c ttyS1 /proc/pins"), "0\n")
        self.command("sleep 20000000 < /dev/ttyS1 &")
        self.assertEqual(self.command("grep ttyS1 /proc/pins"), "4 ttyS1\n5 ttyS1\n")
        # bytes go out and come in as they are, with nothing added and nothing echoed
        self.command("echo to the far end > /dev/ttyS1")
        self.assertEqual(received(15), b"to the far end\n")
        self.sim.send("head -n 1 /dev/ttyS1\r")
        time.sleep(0.3)
        far.sendall(b"from the far end\n")
        self.sim.expect(r"(?m)head -n 1 /dev/ttyS1\nfrom the far end\n" + PROMPT)
        far.settimeout(0.3)
        with self.assertRaises(TimeoutError):
            far.recv(1)

        # the speed is the terminal's, and is kept for the next program that opens it
        self.assertIn("speed 115200 baud;", self.command("stty < /dev/ttyS1"))
        self.assertEqual(self.command("stty 9600 < /dev/ttyS1; kill %1; wait; grep -c ttyS1 /proc/pins"), "0\n")
        self.assertIn("speed 9600 baud;", self.command("stty < /dev/ttyS1"))
        self.assertEqual(self.command("stty 100 < /dev/ttyS1"), "stty: Invalid argument\n")
        self.assertIn("busy", self.command("gpio 5 up; cat /dev/ttyS1; gpio 5 in"))
        # the console's own port takes a speed as well
        self.assertIn("speed 115200 baud;", self.command("stty"))


def sounds(path):
    """The sounds in a recording picocalc-sim made, each as the pitch on the left, the pitch
    on the right and how long it lasted, with the quiet between them left out."""
    with wave.open(path) as w:
        rate, count = w.getframerate(), w.getnframes()
        samples = struct.unpack(f"<{2 * count}h", w.readframes(count))
    window = rate // 50
    # for each fiftieth of a second, how far the level swings and how often it rises through
    # its average, on each side
    swings, rises = [], []
    for start in range(0, count - window + 1, window):
        swing, rise = [], []
        for side in (0, 1):
            part = samples[2 * start + side:2 * (start + window) + side:2]
            middle = sum(part) / window
            swing.append(max(part) - min(part))
            # the sample before is needed for a rise that falls between two windows
            before = samples[2 * (start - 1) + side:2 * start + side:2] if start else ()
            rise.append(sum(1 for a, b in zip(before + part, (before + part)[1:]) if a < middle <= b))
        swings.append(max(swing))
        rises.append(rise)
    loud = max(swings, default=0) / 4
    found, first = [], None
    for i, swing in enumerate(swings + [0]):
        if swing > loud and first is None:
            first = i
        elif swing <= loud and first is not None:
            # the windows a sound begins and ends in have only a part of it
            inside = rises[first + 1:i - 1] or rises[first:i]
            found.append(tuple(round(sum(r[side] for r in inside) * 50 / len(inside)) for side in (0, 1))
                         + (round((i - first) / 50, 2),))
            first = None
    return found


class AudioTest(DeviceCase):
    def setUp(self):
        directory = tempfile.mkdtemp(prefix="pimix-audio-")
        self.addCleanup(shutil.rmtree, directory, ignore_errors=True)
        self.recording = os.path.join(directory, "heard.wav")
        self.ARGS = ("--wav", self.recording)
        super().setUp()

    def write_file(self, name, data):
        """Makes a file on the device out of printf commands."""
        self.command(f": > {name}")
        for at in range(0, len(data), 32):
            self.command(f"printf '{''.join(f'\\{byte:03o}' for byte in data[at:at + 32])}' >> {name}")

    def test_playing(self):
        self.assertEqual(self.command("beep -f 1000 -l 500; echo $?; sleep 1"), "0\n")

        # a WAV file of 8 bits on one channel: 0.4 s of 500 Hz
        wav = io.BytesIO()
        with wave.open(wav, "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(1)
            w.setframerate(8000)
            w.writeframes((b"\xc0" * 8 + b"\x40" * 8) * 200)
        header = wav.getvalue()[:44]
        self.write_file("/tmp/tone.wav", header + (b"\xc0" * 8 + b"\x40" * 8) * 2)
        # the rest of its samples, which the header counts, are the same 32 bytes again
        self.command("i=0; while [ $i -lt 99 ]; do tail -c 32 /tmp/tone.wav; i=$((i+1)); done > /tmp/more; "
                     "cat /tmp/more >> /tmp/tone.wav")
        self.assertEqual(self.command("wc -c < /tmp/tone.wav"), f"{len(wav.getvalue())}\n")
        self.assertEqual(self.command("play /tmp/tone.wav; echo $?; sleep 1"), "0\n")

        # samples alone, of 16 bits on two channels: 250 Hz on the left and 1000 Hz on the right
        high, low = struct.pack("<h", 12000), struct.pack("<h", -12000)
        self.write_file("/tmp/wave", b"".join((high if frame < 32 else low) + (high if frame % 16 < 8 else low)
                                              for frame in range(64)))
        self.command("i=0; while [ $i -lt 75 ]; do cat /tmp/wave; i=$((i+1)); done > /tmp/samples")
        self.assertEqual(self.command("play -r 16000 -b 16 -c 2 /tmp/samples; echo $?; sleep 1"), "0\n")
        # and from the standard input, at the rate and width a write has unless it is told otherwise
        self.assertEqual(self.command("tail -c 3200 /tmp/tone.wav > /dev/audio; sleep 1"), "")

        # one program at a time
        self.command("sleep 20000000 > /dev/audio &")
        self.assertRegex(self.command("beep"), r"^beep: /dev/audio: .*[Bb]usy\n$")
        self.command("kill %1; wait")
        self.assertEqual(self.command("play /bin/echo"),
                         "play: /bin/echo: not a WAV file; give -r RATE to play it as samples\n")
        self.assertEqual(self.command("play -r 100 /tmp/samples"),
                         "play: /tmp/samples: 100 samples a second of 16 bits on 1 channels cannot be played\n")

        self.sim.close()
        if keep := os.environ.get("PIMIX_KEEP_RECORDING"):
            shutil.copy(self.recording, keep)
        heard = sounds(self.recording)
        expected = [(1000, 1000, 0.5), (500, 500, 0.4), (250, 1000, 0.3), (500, 500, 0.4)]
        self.assertEqual(len(heard), len(expected), heard)
        for (left, right, lasted), (want_left, want_right, want_lasted) in zip(heard, expected):
            # a pitch is counted in fiftieths of a second, which is not exact
            self.assertAlmostEqual(left, want_left, delta=want_left * 0.02, msg=heard)
            self.assertAlmostEqual(right, want_right, delta=want_right * 0.02, msg=heard)
            self.assertAlmostEqual(lasted, want_lasted, delta=0.045, msg=heard)


if __name__ == "__main__":
    unittest.main()
