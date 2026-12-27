"""Files sent to and from the machine over the serial port with XMODEM."""

import os
import re
import shutil
import tempfile
import unittest

from cards import check_ext2, ext2, ext2_file, partitioned
from board import BUILD
from simulator import UF2, Simulator

# to be searched for with (?m)
PROMPT = r"^/\S* # $"
STAGE = os.path.join(BUILD, "user", "stage")

SOH, STX, EOT, ACK, NAK, CAN, PAD = b"\x01", b"\x02", b"\x04", b"\x06", b"\x15", b"\x18", b"\x1a"


def crc16(data):
    crc = 0
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021 if crc & 0x8000 else crc << 1) & 0xffff
    return crc


def packet(number, data, size=128, crc=True):
    """One block as XMODEM sends it, filled up to its size."""
    data = data + PAD * (size - len(data))
    check = crc16(data).to_bytes(2, "big") if crc else bytes([sum(data) & 0xff])
    return (SOH if size == 128 else STX) + bytes([number & 0xff, ~number & 0xff]) + data + check


class TransferTest(unittest.TestCase):
    def start(self, card=None):
        # --fast for the reason given in test_system.py; at the speed of a real machine, since
        # each side gives the other only so long to answer
        self.sim = Simulator(UF2, card=card, terminal=True, throttled=True, args=("--fast",))
        self.addCleanup(self.sim.close)
        try:
            self.sim.expect("(?m)" + PROMPT, timeout=10)
        except AssertionError:
            # the first prompt can have gone by before the terminal was connected
            self.sim.send("\r")
            self.sim.expect("(?m)" + PROMPT, timeout=20)

    def command(self, text, timeout=30):
        self.sim.send(text + "\r")
        match = self.sim.expect("(?m)" + re.escape(text) + r"\n((?s:.*?))" + PROMPT, timeout=timeout)
        return match.group(1)

    def send_file(self, command, data, size=128, crc=True):
        """Types a command that receives, and plays the part of the terminal program that sends."""
        self.sim.send(command + "\r")
        self.sim.read_past(b"start the XMODEM send now\r\n")
        if crc:
            self.assertEqual(self.sim.read_bytes(1), b"C")
        else:
            # a sender that knows nothing of CRCs waits until it is asked in the old way
            self.sim.read_past(NAK, timeout=60)
        for number, at in enumerate(range(0, len(data), size), start=1):
            self.sim.send_bytes(packet(number, data[at:at + size], size, crc))
            answer = self.sim.read_bytes(1)
            # it may have asked again while the first block was on its way
            while number == 1 and answer in (b"C", NAK):
                answer = self.sim.read_bytes(1)
            self.assertEqual(answer, ACK)
        self.sim.send_bytes(EOT)
        self.assertEqual(self.sim.read_bytes(1), ACK)

    def receive_file(self, command):
        """Types a command that sends, and plays the part of the terminal program that receives.
        Returns what came and the kinds of block it came in."""
        self.sim.send(command + "\r")
        self.sim.read_past(b"start the XMODEM receive now\r\n")
        self.sim.send_bytes(b"C")
        data, kinds, number = b"", b"", 1
        while (kind := self.sim.read_bytes(1)) != EOT:
            self.assertIn(kind, (SOH, STX))
            kinds += kind
            size = 128 if kind == SOH else 1024
            rest = self.sim.read_bytes(2 + size + 2)
            self.assertEqual(rest[:2], bytes([number & 0xff, ~number & 0xff]))
            self.assertEqual(crc16(rest[2:2 + size]), int.from_bytes(rest[-2:], "big"))
            data += rest[2:2 + size]
            number += 1
            self.sim.send_bytes(ACK)
        self.sim.send_bytes(ACK)
        return data, kinds

    def test_receiving(self):
        self.start()
        with open(os.path.join(STAGE, "bin", "echo"), "rb") as f:
            program = f.read()
        padded = len(program) + -len(program) % 128
        self.send_file("rx /tmp/echo2", program)
        self.sim.expect("(?m)" + rf"rx: /tmp/echo2: {padded} bytes\n" + PROMPT)
        # the file as it was, and then what the last block was filled up with, if it was not full
        self.assertEqual(self.command("cmp /bin/echo /tmp/echo2; chmod +x /tmp/echo2; /tmp/echo2 it runs"),
                         ("cmp: EOF on /bin/echo\n" if padded > len(program) else "") + "it runs\n")

        text = b"".join(b"line %d of a text file\n" % i for i in range(200))
        self.send_file("rx -t /tmp/text", text, size=1024)
        self.sim.expect("(?m)" + rf"rx: /tmp/text: {len(text)} bytes\n" + PROMPT)
        self.assertEqual(self.command("tail -n 1 /tmp/text; wc -c < /tmp/text").split("\n")[:2],
                         ["line 199 of a text file", str(len(text))])

        # blocks with a sum of their bytes, for a sender that knows no better
        self.send_file("rx -t /tmp/old", b"the old way\n", crc=False)
        self.sim.expect("(?m)" + r"rx: /tmp/old: 12 bytes\n" + PROMPT, timeout=20)
        self.assertEqual(self.command("cat /tmp/old"), "the old way\n")

    def test_receiving_what_goes_wrong(self):
        self.start()
        first, second = b"A" * 128, b"second and last\n"
        self.sim.send("rx -t /tmp/f\r")
        self.sim.read_past(b"start the XMODEM send now\r\n")
        self.assertEqual(self.sim.read_bytes(1), b"C")
        # a block damaged on the way is asked for again: the first as the file was asked for
        damaged = bytearray(packet(1, first))
        damaged[50] ^= 0x40
        self.sim.send_bytes(bytes(damaged))
        self.assertEqual(self.sim.read_bytes(1, timeout=20), b"C")
        self.sim.send_bytes(packet(1, first))
        self.assertEqual(self.sim.read_bytes(1), ACK)
        # one sent a second time, as if the answer had been lost, is taken once
        self.sim.send_bytes(packet(1, first))
        self.assertEqual(self.sim.read_bytes(1), ACK)
        damaged = bytearray(packet(2, second))
        damaged[-1] ^= 1
        self.sim.send_bytes(bytes(damaged))
        self.assertEqual(self.sim.read_bytes(1, timeout=20), NAK)
        # and one cut short, when no more of it comes
        self.sim.send_bytes(packet(2, second)[:70])
        self.assertEqual(self.sim.read_bytes(1, timeout=20), NAK)
        self.sim.send_bytes(packet(2, second))
        self.assertEqual(self.sim.read_bytes(1), ACK)
        self.sim.send_bytes(EOT)
        self.assertEqual(self.sim.read_bytes(1), ACK)
        self.sim.expect("(?m)" + rf"rx: /tmp/f: {128 + len(second)} bytes\n" + PROMPT)
        self.assertEqual(self.command("tail -c 20 /tmp/f"), "AAAA" + second.decode())

        # a sender that gives up leaves no file and a shell that still listens
        self.sim.send("rx /tmp/g\r")
        self.sim.read_past(b"start the XMODEM send now\r\n")
        self.assertEqual(self.sim.read_bytes(1), b"C")
        self.sim.send_bytes(packet(1, first))
        self.assertEqual(self.sim.read_bytes(1), ACK)
        self.sim.send_bytes(CAN + CAN)
        self.sim.expect("(?m)" + r"rx: /tmp/g: the sender gave up\n" + PROMPT, timeout=20)
        self.assertEqual(self.command("ls /tmp/g; echo still here"),
                         "ls: lstat /tmp/g: No such file or directory\nstill here\n")
        self.assertEqual(self.command("rx; rx /nowhere/f; rx /tmp/f < /dev/null"),
                         "usage: rx [-t] FILE\nrx: /nowhere/f: No such file or directory\n"
                         "rx: the file comes over the terminal rx is run from, and this is not one\n")

    def test_sending(self):
        self.start()
        with open(os.path.join(STAGE, "bin", "echo"), "rb") as f:
            program = f.read()
        padded = program + PAD * (-len(program) % 128)
        data, kinds = self.receive_file("sx /bin/echo")
        self.sim.expect("(?m)" + rf"sx: /bin/echo: {len(program)} bytes\n" + PROMPT)
        self.assertEqual((data, kinds), (padded, SOH * (len(padded) // 128)))
        # large blocks for as long as the file fills them, and small ones for the rest
        data, kinds = self.receive_file("sx -k /bin/echo")
        self.sim.expect("(?m)" + rf"sx: /bin/echo: {len(program)} bytes\n" + PROMPT)
        # the small blocks are counted from what is left of the file itself, which padding can
        # bring up to a whole large block
        self.assertEqual((data, kinds), (padded, STX * (len(program) // 1024) + SOH * ((len(program) % 1024 + 127) // 128)))

        # a block the receiver did not get whole is sent again
        self.assertEqual(self.command("printf 'a short file\\n' > /tmp/s"), "")
        self.sim.send("sx /tmp/s\r")
        self.sim.read_past(b"start the XMODEM receive now\r\n")
        self.sim.send_bytes(b"C")
        block = self.sim.read_bytes(133)
        self.sim.send_bytes(NAK)
        self.assertEqual(self.sim.read_bytes(133), block)
        self.sim.send_bytes(ACK)
        self.assertEqual(self.sim.read_bytes(1), EOT)
        self.sim.send_bytes(ACK)
        self.sim.expect("(?m)" + r"sx: /tmp/s: 13 bytes\n" + PROMPT)
        self.assertEqual(block, packet(1, b"a short file\n"))
        self.assertEqual(self.command("sx /nowhere"), "sx: /nowhere: No such file or directory\n")

    def test_with_the_programs_a_terminal_program_runs(self):
        # lrzsz's, which picocom, minicom and others run to send and receive a file
        if not (os.path.exists("/usr/bin/sx") and os.path.exists("/usr/bin/rx")):
            self.skipTest("lrzsz is not installed")
        directory = tempfile.mkdtemp(prefix="pimix-xmodem-")
        self.addCleanup(shutil.rmtree, directory, ignore_errors=True)
        original = os.path.join(STAGE, "bin", "echo")
        with open(original, "rb") as f:
            program = f.read()
        self.start()

        for options in ([], ["-k"]):
            self.sim.send("rx /tmp/got\r")
            self.sim.read_past(b"start the XMODEM send now\r\n")
            status, said = self.sim.run_on_port(["/usr/bin/sx", *options, original])
            self.assertEqual(status, 0, said)
            self.sim.expect("(?m)" + rf"rx: /tmp/got: {len(program) + -len(program) % 128} bytes\n" + PROMPT)
            self.assertEqual(self.command("cmp /bin/echo /tmp/got"),
                             "cmp: EOF on /bin/echo\n" if len(program) % 128 else "")

        # lrzsz asks for blocks with a sum unless told to ask for a CRC
        for number, options in enumerate(([], ["-c"])):
            self.sim.send("sx /bin/echo\r")
            self.sim.read_past(b"start the XMODEM receive now\r\n")
            status, said = self.sim.run_on_port(["/usr/bin/rx", *options, f"got{number}"], cwd=directory)
            self.assertEqual(status, 0, said)
            self.sim.expect("(?m)" + rf"sx: /bin/echo: {len(program)} bytes\n" + PROMPT)
            with open(os.path.join(directory, f"got{number}"), "rb") as f:
                self.assertEqual(f.read(), program + PAD * (-len(program) % 128))

    def test_a_received_file_is_still_on_the_card_after_a_restart(self):
        directory = tempfile.mkdtemp(prefix="pimix-card-")
        self.addCleanup(shutil.rmtree, directory, ignore_errors=True)
        image = os.path.join(directory, "card.img")
        _, second = partitioned(image)
        ext2(image, second)
        self.start(image)
        sent = bytes(range(256)) * 20
        self.send_file("rx /mnt/sd/received", sent)
        self.sim.expect("(?m)" + rf"rx: /mnt/sd/received: {len(sent)} bytes\n" + PROMPT)
        self.sim.send("reboot\r")
        self.sim.expect("(?m)" + r"Restarting\.\n(?s:.*?)" + PROMPT, timeout=30)
        self.assertEqual(self.command("cksum < /mnt/sd/received | cut -d ' ' -f 2"), f"{len(sent)}\n")
        self.sim.send("halt\r")
        self.sim.expect(r"The system has stopped\.\n")
        self.sim.close()
        status, said = check_ext2(image, second)
        self.assertEqual(status, 0, said)
        self.assertEqual(ext2_file(image, second, "/received"), sent)


if __name__ == "__main__":
    unittest.main()
