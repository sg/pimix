"""Runs a Pimix UF2 in picocalc-sim and talks to it over UART0."""

import os
import re
import socket
import subprocess
import threading
import time
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SIM = os.environ.get("PICOCALC_SIM", os.path.join(REPO, "..", "picocalc_sim", "build", "picocalc-sim"))
UF2 = os.environ.get("PIMIX_UF2", os.path.join(REPO, "build", "pimix.uf2"))


def _free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Simulator:
    """With terminal set, what the tests see is what a terminal program on the USB-C port would
    receive from then on, byte for byte except that carriage returns are dropped. Without it
    they see what picocalc-sim prints, which is everything since power-on but only whole
    lines, so a prompt does not show until something follows it."""

    def __init__(self, uf2=UF2, card=None, args=(), terminal=False):
        for path, what in ((SIM, "picocalc-sim"), (uf2, "UF2")):
            if not os.path.exists(path):
                raise unittest.SkipTest(f"{what} not found at {path}")
        self._port = _free_port()
        # --flash none and --no-card keep the run away from the flash and card images that
        # picocalc-sim saves under ~/.local/share for interactive use
        command = [SIM, "--headless", "--unthrottled", "--console", "--flash", "none",
                   "--uart0-tcp", f"127.0.0.1:{self._port}"]
        command += ["--card", card] if card else ["--no-card"]
        command += list(args) + [uf2]
        self._proc = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self._uart = bytearray()
        self._log = bytearray()
        self._seen = 0
        self._sock = None
        self._readers = []
        for stream, sink in ((self._proc.stdout, self._uart), (self._proc.stderr, self._log)):
            reader = threading.Thread(target=self._drain, args=(stream, sink), daemon=True)
            reader.start()
            self._readers.append(reader)
        self._terminal = bytearray() if terminal else None
        if terminal:
            self._connect()
            threading.Thread(target=self._receive, daemon=True).start()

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
        try:
            while chunk := self._sock.recv(4096):
                self._terminal.extend(chunk.replace(b"\r", b""))
        except OSError:
            pass

    @staticmethod
    def _drain(stream, sink):
        while chunk := stream.read1(4096):
            sink.extend(chunk)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def close(self):
        if self._sock:
            self._sock.close()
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
        if not self._sock:
            self._connect()
        self._sock.sendall(text.encode())

    def _report(self):
        report = f"--- UART0 ---\n{self.output}\n--- picocalc-sim ---\n{self.log}"
        if self._terminal is not None:
            report += f"\n--- UART0 since power-on ---\n{self._uart.decode('utf-8', 'replace')}"
        return report
