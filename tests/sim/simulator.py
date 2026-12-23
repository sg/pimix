"""Runs a Pimix UF2 in picocalc-sim and talks to it over UART0."""

import os
import re
import shlex
import shutil
import socket
import subprocess
import tempfile
import threading
import time
import unittest

from board import BOARD, BUILD
from screen import Screen

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SIM = os.environ.get("PICOCALC_SIM", os.path.join(REPO, "..", "picocalc_sim", "build", "picocalc-sim"))
UF2 = os.environ.get("PIMIX_UF2", os.path.join(BUILD, BOARD.image))
# What the shell's line editor sends to a terminal on a serial port to find out its width: the
# cursor is sent as far right as it goes and the terminal asked where it is, then put back.
WIDTH_QUESTION = b"\x1b7\x1b[999C\x1b[6n\x1b8"
# The colours that /etc/profile has the prompt and ls written in, which are left out of the text too
# unless a test asks for them.
COLOURS = re.compile(rb"\x1b\[(?:1;3[1-6])?m")
# what init writes on a terminal that has no shell until someone asks for one
ENTER_HINT = b"Press Enter for a shell."


def _free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


# What the kernel says of a program that has ended, if it was built with PIMIX_MEASURE. It is taken
# out of what the tests see and put at the end of the file that PIMIX_MEASURED gives.
MEASURED = re.compile(rb"\x1e([^\x1f]*)\x1f")


def _take_measurements(data):
    """Splits what has come into what the tests see and what is still to be looked at."""
    log = os.environ.get("PIMIX_MEASURED")
    if not log:
        return data, b""
    if found := MEASURED.findall(data):
        with open(log, "ab") as f:
            f.write(b"".join(line + b"\n" for line in found))
        data = MEASURED.sub(b"", data)
    # a report whose end has yet to come waits for it
    at = data.find(b"\x1e")
    return (data, b"") if at < 0 else (data[:at], data[at:])


class Simulator:
    """With terminal set, what the tests see is what a terminal program on the USB-C port would
    receive from then on, byte for byte except that carriage returns are dropped. Without it
    they see what picocalc-sim prints, which is everything since power-on but only whole
    lines, so a prompt does not show until something follows it.

    With keyboard set the PicoCalc's own keyboard can be typed at and its screen read. The
    machine then runs no faster than a real one, so that a key is down for as long as a
    finger would hold it and is not taken for one held to repeat. With throttled set it is
    held to that speed too, for a test in which the machine waits a time for an answer that
    the test has to give within it.

    The shell's question about the terminal's width is answered as a terminal program would,
    with the width in columns, and is left out of what the tests see as text."""

    columns = 80

    # whether a shell on the serial port is asked for as soon as init offers one
    presses_enter = True
    # whether the colours of the prompt and of ls are kept in the text
    keeps_colours = False

    def __init__(self, uf2=UF2, card=None, args=(), terminal=False, keyboard=False, throttled=False):
        for path, what in ((SIM, "picocalc-sim"), (uf2, "UF2")):
            if not os.path.exists(path):
                raise unittest.SkipTest(f"{what} not found at {path}")
        self._port = _free_port()
        # --flash none and --no-card keep the run away from the flash and card images that
        # picocalc-sim saves under ~/.local/share for interactive use. --protection has it enforce
        # memory protection as the board does, so that a program that strays fails here too.
        command = [SIM, "--headless", "--console", "--protection", "--flash", "none",
                   "--uart0-tcp", f"127.0.0.1:{self._port}"]
        command += ["--card", card] if card else ["--no-card"]
        self._dir = self._script = None
        self._shots = 0
        if keyboard:
            # picocalc-sim reads its script a line at a time, so through a FIFO it can be told
            # what to do as the test goes along
            self._dir = tempfile.mkdtemp(prefix="pimix-sim-")
            fifo = os.path.join(self._dir, "script")
            os.mkfifo(fifo)
            command += ["--script", fifo]
        elif not throttled:
            command += ["--unthrottled"]
        # PICOCALC_SIM_ARGS, such as --rp2350-rom A2, comes first so that a test's own options win
        command += shlex.split(os.environ.get("PICOCALC_SIM_ARGS", "")) + list(args) + [uf2]
        self._proc = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self._uart = bytearray()
        self._log = bytearray()
        self._seen = 0
        self._sock = None
        self._send_lock = threading.Lock()
        self._readers = []
        for stream, sink in ((self._proc.stdout, self._uart), (self._proc.stderr, self._log)):
            reader = threading.Thread(target=self._drain, args=(stream, sink), daemon=True)
            reader.start()
            self._readers.append(reader)
        if keyboard:
            self._open_script(fifo)
        self._terminal = bytearray() if terminal else None
        self._raw = bytearray()
        self._raw_seen = 0
        if terminal:
            self._connect()
            threading.Thread(target=self._receive, daemon=True).start()

    def _open_script(self, fifo):
        deadline = time.monotonic() + 10
        while self._script is None:
            try:
                # fails until picocalc-sim has opened its end, where a plain open would wait
                # for ever if picocalc-sim never did
                self._script = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
            except OSError:
                if time.monotonic() > deadline or self._proc.poll() is not None:
                    self.close()
                    raise
                time.sleep(0.02)

    def script(self, line):
        """Gives picocalc-sim one line of a script, as its --script option takes them."""
        os.write(self._script, (line + "\n").encode())

    def type(self, text):
        """Types at the PicoCalc's keyboard; a newline is the Enter key."""
        self.script("type " + text.replace("\\", "\\\\").replace("\n", "\\n"))

    def key(self, chord):
        """Presses keys together, as in "ctrl+c", "alt+f2" or "brk"."""
        self.script("key " + chord)

    def screen(self, font=None):
        """What the PicoCalc's screen shows once everything typed so far has been."""
        self._shots += 1
        path = os.path.join(self._dir, f"screen-{self._shots}.png")
        self.script("screenshot " + path)
        deadline = time.monotonic() + 30
        while f"screenshot: {path}" not in self.log:
            if self._proc.poll() is not None or time.monotonic() > deadline:
                raise AssertionError(f"picocalc-sim saved no picture of the screen\n{self._report()}")
            time.sleep(0.02)
        return Screen(path, font)

    def expect_screen(self, pattern, timeout=10, font=None):
        """Waits for the text on the screen to match a regular expression; returns the screen."""
        deadline = time.monotonic() + timeout
        while True:
            screen = self.screen(font)
            if re.search(pattern, screen.text):
                return screen
            if time.monotonic() > deadline:
                raise AssertionError(f"no {pattern!r} on the screen within {timeout} s:\n{screen.text}\n{self._report()}")
            time.sleep(0.1)

    def _connect(self):
        deadline = time.monotonic() + 10
        while not self._sock:
            try:
                self._sock = socket.create_connection(("127.0.0.1", self._port), timeout=5)
            except OSError:
                if time.monotonic() > deadline or self._proc.poll() is not None:
                    raise
                time.sleep(0.02)
        self._sock.settimeout(None)

    def _receive(self):
        # the end of what has come, for a question split between two chunks
        window = rest = asked = b""
        try:
            while chunk := self._sock.recv(4096):
                chunk, rest = _take_measurements(rest + chunk)
                # The answer goes before the prompt after the question can be seen, so that it
                # comes before anything a test types at the prompt.
                window += chunk
                while (at := window.find(WIDTH_QUESTION)) >= 0:
                    self.send_bytes(f"\x1b[24;{self.columns}R".encode())
                    window = window[at + len(WIDTH_QUESTION):]
                window = window[-(len(WIDTH_QUESTION) - 1):]
                asked += chunk
                if BOARD.serial_waits and self.presses_enter and ENTER_HINT in asked:
                    self.send_bytes(b"\r")
                    asked = b""
                asked = asked[-len(ENTER_HINT):]
                self._raw.extend(chunk)
                # What is left out goes once all of it has come. The text is changed in one step, as a
                # test may be reading it.
                start = max(0, len(self._terminal) - len(WIDTH_QUESTION))
                tail = bytes(self._terminal[start:]) + chunk.replace(b"\r", b"")
                tail = tail.replace(WIDTH_QUESTION, b"")
                self._terminal[start:] = tail if self.keeps_colours else COLOURS.sub(b"", tail)
        except OSError:
            pass

    @staticmethod
    def _drain(stream, sink):
        rest = b""
        while chunk := stream.read1(4096):
            chunk, rest = _take_measurements(rest + chunk)
            sink.extend(chunk)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def close(self):
        if self._sock:
            self._sock.close()
        if self._script is not None:
            os.close(self._script)
            self._script = None
        if self._dir:
            shutil.rmtree(self._dir, ignore_errors=True)
        self._proc.terminate()
        try:
            self._proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self._proc.kill()
        for reader in self._readers:
            reader.join(timeout=5)
        self._proc.stdout.close()
        self._proc.stderr.close()

    @property
    def output(self):
        """Everything the firmware has sent on UART0 so far."""
        source = self._uart if self._terminal is None else self._terminal
        return bytes(source).decode("utf-8", "replace")

    @property
    def log(self):
        """picocalc-sim's own messages, such as fault and lock-up reports."""
        return self._log.decode("utf-8", "replace")

    def expect(self, pattern, timeout=10, panic_ok=False):
        """Wait for a regular expression in the UART0 output after the previous match.

        A kernel panic ends the wait at once unless panic_ok is set, which a test of the
        panic and fault reports needs.
        """
        deadline = time.monotonic() + timeout
        while True:
            match = re.search(pattern, self.output[self._seen:])
            if match:
                self._seen += match.end()
                return match
            if not panic_ok and "panic:" in self.output[self._seen:]:
                raise AssertionError(f"kernel panic while waiting for {pattern!r}\n{self._report()}")
            if self._proc.poll() is not None:
                raise AssertionError(f"picocalc-sim exited while waiting for {pattern!r}\n{self._report()}")
            if time.monotonic() > deadline:
                raise AssertionError(f"no {pattern!r} within {timeout} s\n{self._report()}")
            time.sleep(0.02)

    def send(self, text):
        """Send text to UART0 as a terminal program on the USB-C port would."""
        self.send_bytes(text.encode())

    def send_bytes(self, data):
        """Send bytes to UART0 exactly as they are."""
        if not self._sock:
            self._connect()
        # the answer to a width question is sent from another thread
        with self._send_lock:
            self._sock.sendall(data)

    def read_bytes(self, count, timeout=10):
        """The next count bytes that UART0 sent, exactly as they were, for a test of something
        that is not text. Needs terminal to have been set."""
        deadline = time.monotonic() + timeout
        while len(self._raw) - self._raw_seen < count:
            if time.monotonic() > deadline or self._proc.poll() is not None:
                got = bytes(self._raw[self._raw_seen:])
                raise AssertionError(f"{len(got)} of {count} bytes within {timeout} s: {got!r}\n{self._report()}")
            time.sleep(0.005)
        data = bytes(self._raw[self._raw_seen:self._raw_seen + count])
        self._raw_seen += count
        return data

    def read_past(self, marker, timeout=10):
        """Moves to just after some bytes that UART0 sent, so that read_bytes() gives what follows."""
        deadline = time.monotonic() + timeout
        while (at := self._raw.find(marker, self._raw_seen)) < 0:
            if time.monotonic() > deadline or self._proc.poll() is not None:
                raise AssertionError(f"no {marker!r} within {timeout} s\n{self._report()}")
            time.sleep(0.005)
        self._raw_seen = at + len(marker)

    def run_on_port(self, command, cwd=None, timeout=120):
        """Runs a program with UART0 as its standard input and output, which is how a terminal
        program runs the command that sends or receives a file. What UART0 sent before the
        place read_bytes() and read_past() have reached is not given to it. Returns the
        program's exit status and what it wrote to its standard error."""
        proc = subprocess.Popen(command, cwd=cwd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        said = bytearray()

        def to_port():
            while chunk := proc.stdout.read1(4096):
                self.send_bytes(chunk)

        threads = [threading.Thread(target=to_port, daemon=True),
                   threading.Thread(target=self._drain, args=(proc.stderr, said), daemon=True)]
        for thread in threads:
            thread.start()
        deadline = time.monotonic() + timeout
        while proc.poll() is None:
            if time.monotonic() > deadline:
                proc.kill()
                raise AssertionError(f"{command[0]} still running after {timeout} s: {said.decode(errors='replace')}\n{self._report()}")
            if len(self._raw) > self._raw_seen:
                data = bytes(self._raw[self._raw_seen:])
                self._raw_seen += len(data)
                try:
                    proc.stdin.write(data)
                    proc.stdin.flush()
                except BrokenPipeError:
                    break
            else:
                time.sleep(0.002)
        status = proc.wait()
        for thread in threads:
            thread.join(timeout=5)
        proc.stdin.close()
        proc.stdout.close()
        proc.stderr.close()
        return status, said.decode(errors="replace")

    def _report(self):
        report = f"--- UART0 ---\n{self.output}\n--- picocalc-sim ---\n{self.log}"
        if self._terminal is not None:
            report += f"\n--- UART0 since power-on ---\n{self._uart.decode('utf-8', 'replace')}"
        return report
