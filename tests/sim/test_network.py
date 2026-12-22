"""The network: the radio, addresses, sockets, and the programs that use them.

picocalc-sim's radio joins a network of its own, on which 10.0.2.2 is this machine: a
connection from Pimix to 10.0.2.2 reaches a server here, and --forward lets a client here
reach a server on Pimix.
"""

import ftplib
import http.server
import io
import os
import re
import shutil
import socket
import struct
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request

from cards import ext2, ext2_file, partitioned
from board import BUILD, needs
from simulator import UF2, Simulator

SYSTEM_UF2 = os.path.join(BUILD, "tests", "system", "system_test.uf2")
STAGE = os.path.join(BUILD, "user", "stage")
# to be searched for with (?m)
PROMPT = r"^/\S* # $"
NETWORK = "Home"
KEY = "secret99"
ROOT_PASSWORD = "open-sesame"
IAC, DONT, DO, WONT, WILL, SB, SE = 255, 254, 253, 252, 251, 250, 240
JOINED = f'wlan0: joining "{NETWORK}"\nwlan0: joined "{NETWORK}", address 10.0.2.15 from DHCP\n'


def free_port():
    """A port on this machine that nothing is using."""
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class NetworkCase(unittest.TestCase):
    # the ports of Pimix that the test reaches from this machine
    FORWARD = ()
    IMAGE = UF2
    KEYBOARD = False

    def setUp(self):
        self.ports = {port: free_port() for port in self.FORWARD}
        self.start()

    def start(self, card=None, extra=()):
        args = ["--fast", "--wifi-ap", f"{NETWORK}:{KEY}"]
        for port, here in self.ports.items():
            args += ["--forward", f"{here}:{port}"]
        self.sim = Simulator(self.IMAGE, card=card, terminal=True, keyboard=self.KEYBOARD, args=tuple(args) + tuple(extra))
        self.addCleanup(self.sim.close)
        try:
            self.sim.expect("(?m)" + PROMPT, timeout=20)
        except AssertionError:
            # the first prompt can have gone by before the terminal was connected
            self.sim.send("\r")
            self.sim.expect("(?m)" + PROMPT, timeout=20)

    def command(self, text, timeout=60):
        self.sim.send(text + "\r")
        match = self.sim.expect("(?m)" + re.escape(text) + r"\n((?s:.*?))" + PROMPT, timeout=timeout)
        return match.group(1)

    def join(self):
        # the kernel says on the console how a join went
        self.assertEqual(self.command(f"wifi join -n {NETWORK} {KEY}"), JOINED)

    def give_root_a_password(self):
        """Without one, root gets in at the machine's own terminals and nowhere else."""
        self.sim.send("passwd\r")
        self.sim.expect(r"New password: $", timeout=20)
        self.sim.send(ROOT_PASSWORD + "\r")
        self.sim.expect(r"Again: $", timeout=20)
        self.sim.send(ROOT_PASSWORD + "\r")
        self.sim.expect(r"(?m)^the password of root is changed\n" + PROMPT, timeout=30)

    def serve(self, command):
        """Starts a server on Pimix and gives it time to be listening."""
        self.assertRegex(self.command(command + " &"), r"^\[1\] \d+\n$")
        time.sleep(0.5)


class RadioTest(NetworkCase):
    def test_joining_and_leaving(self):
        self.assertEqual(self.command("wifi; echo $?"), "not joined to a network\n1\n")
        self.assertRegex(self.command("wifi scan"), rf"^ *-\d+ dBm  channel \d+ +key +{NETWORK}\n$")
        self.assertEqual(self.command("ifconfig | head -n 2"), "lo     127.0.0.1  mask 255.0.0.0\nwlan0  no address yet (dhcp)\n")
        self.assertEqual(self.command(f"wifi join Nowhere {KEY}; echo $?"),
                         'wlan0: joining "Nowhere"\nwlan0: "Nowhere" was not joined: it is not in range\n'
                         'wifi: no network called "Nowhere" is in range\n1\n')
        self.assertEqual(self.command(f"wifi join {NETWORK} not-the-key; echo $?"),
                         f'wlan0: joining "{NETWORK}"\nwlan0: "{NETWORK}" was not joined: it does not accept the key\n'
                         f'wifi: "{NETWORK}" does not accept the key\n1\n')
        self.assertEqual(self.command("ls /etc/wifi.conf 2>&1 | wc -l; wifi up"),
                         '1\nwifi: no network is remembered; "wifi join NAME" remembers one\n')

        self.assertEqual(self.command(f"wifi join {NETWORK} {KEY}; echo $?"), JOINED + "0\n")
        self.assertRegex(self.command("wifi; echo $?"), rf'^joined: "{NETWORK}", signal -\d+ dBm\n0\n$')
        self.assertRegex(self.command("ifconfig"),
                         r"^lo     127.0.0.1  mask 255.0.0.0\n"
                         r"wlan0  10.0.2.15  mask 255.255.255.0  gateway 10.0.2.2  dns 10.0.2.3  \(dhcp\)\n"
                         rf'       ([0-9a-f]{{2}}:){{5}}[0-9a-f]{{2}}  joined to "{NETWORK}"\n$')
        # the key is in the file, which only its owner may read
        self.assertRegex(self.command("cat /etc/wifi.conf; ls -l /etc/wifi.conf"),
                         rf"^ssid={NETWORK}\nkey={KEY}\nsecurity=wpa2\n-rw------- ")

        self.assertEqual(self.command("wifi leave; wifi"), "not joined to a network\n")
        self.assertRegex(self.command("wifi up; wifi"), "^" + re.escape(JOINED) + "joined: ")
        self.assertEqual(self.command("wifi forget; wifi; ls /etc/wifi.conf 2>&1 | wc -l"), "not joined to a network\n1\n")

    def test_addresses_given_by_hand(self):
        self.join()
        self.assertEqual(self.command("ifconfig wlan0 10.0.2.99 255.255.255.0 10.0.2.2 10.0.2.3; ifconfig | sed -n 2p"),
                         "wlan0  10.0.2.99  mask 255.255.255.0  gateway 10.0.2.2  dns 10.0.2.3\n")
        self.assertIn("2 sent, 2 received", self.command("ping -c 2 -i 0.2 10.0.2.2"))
        self.assertEqual(self.command("ifconfig wlan0 dhcp; sleep 3; ifconfig | sed -n 2p"),
                         "wlan0  10.0.2.15  mask 255.255.255.0  gateway 10.0.2.2  dns 10.0.2.3  (dhcp)\n")
        self.assertEqual(self.command("ifconfig wlan0 10.0.2; echo $?"), "ifconfig: 10.0.2 is not an address\n2\n")

    def test_ping_and_names(self):
        self.join()
        reply = self.command("ping -c 3 -i 0.2 10.0.2.2; echo $?")
        self.assertRegex(reply, r"^PING 10.0.2.2 \(10.0.2.2\): 56 data bytes\n"
                                r"(64 bytes from 10.0.2.2: seq=\d time=\d+\.\d ms\n){3}"
                                r"--- 10.0.2.2: 3 sent, 3 received, times \S+ ms least/mean/most ---\n0\n$")
        self.assertIn("1 sent, 1 received", self.command("ping -c 1 -s 1400 127.0.0.1"))
        # nothing has this address on the simulator's network
        self.assertEqual(self.command("ping -c 1 -W 0.5 10.0.2.77 | tail -n 2; ping -c 1 -W 0.5 10.0.2.77 > /dev/null; echo $?"),
                         "no answer to seq=0\n--- 10.0.2.77: 1 sent, 0 received ---\n1\n")
        self.assertEqual(self.command("host localhost 10.1.2.3"), "localhost has address 127.0.0.1\n10.1.2.3 has address 10.1.2.3\n")
        # the interrupt key ends it with the count of what was sent
        self.sim.send("ping 10.0.2.2\r")
        self.sim.expect(r"seq=1 time=", timeout=20)
        self.sim.send("\x03")
        self.sim.expect(r"(?m)^--- 10.0.2.2: \d+ sent, \d+ received.*\n" + PROMPT, timeout=20)

    def test_the_light(self):
        self.assertEqual(self.command("cat /dev/led; echo 1 > /dev/led; cat /dev/led; echo 0 > /dev/led; cat /dev/led"), "0\n1\n0\n")
        self.assertEqual(self.command("echo on > /dev/led"), "-sh: write error: Invalid argument\n")


class NoRadioTest(NetworkCase):
    def start(self, card=None, extra=()):
        super().start(card, ("--no-wifi",))

    def test_a_radio_that_does_not_answer(self):
        # the kernel says so on the console when it has given up, which is after the first prompt
        self.sim.expect(r"wlan0: the radio does not answer\n", timeout=60)
        self.sim.send("\r")
        self.sim.expect("(?m)" + PROMPT, timeout=20)
        self.assertEqual(self.command("wifi; echo $?"), "the radio does not answer\n1\n")
        self.assertIn("wlan0: the radio does not answer\n", self.command("dmesg"))
        self.assertEqual(self.command("wifi scan"), "wifi: the radio does not answer\n")
        self.assertEqual(self.command("ifconfig"), "lo     127.0.0.1  mask 255.0.0.0\n")
        # the machine's own address needs no radio
        self.assertIn("1 sent, 1 received", self.command("ping -c 1 127.0.0.1"))


class SocketTest(NetworkCase):
    IMAGE = SYSTEM_UF2
    KEYBOARD = True

    def test_waiting_for_a_key(self):
        self.sim.send("sockets keys\r")
        self.sim.expect(r"(?m)^waiting\n", timeout=20)
        time.sleep(0.3)
        self.sim.key("a")
        self.sim.expect(r"(?m)^key 1 61\n" + PROMPT, timeout=20)

    def test_the_socket_calls(self):
        # the radio takes memory as it starts, and this waits until it has
        self.assertEqual(self.command("wifi"), "not joined to a network\n")
        self.assertEqual(self.command("sockets", timeout=120), "sockets: 0 failures\n")
        # Nothing a socket used is still held once its program has ended. free writes to a file
        # because a second program in a pipeline would be counted or not as it happened to start.
        measure = "free > /tmp/f; tail -n 1 /tmp/f"
        before = self.command(measure)
        self.assertEqual(self.command("sockets", timeout=120), "sockets: 0 failures\n")
        self.assertEqual(self.command(measure), before)


class ConnectionTest(NetworkCase):
    FORWARD = (2000,)

    def test_a_connection_out(self):
        self.join()
        listener = socket.socket()
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        self.addCleanup(listener.close)
        got = []

        def serve():
            conn, _ = listener.accept()
            conn.sendall(b"hello from outside\n")
            data = b""
            while True:
                part = conn.recv(65536)
                if not part:
                    break
                data += part
            got.append(data)
            conn.close()

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        port = listener.getsockname()[1]
        self.assertEqual(self.command(f"(echo from pimix; cat /bin/sh) | nc 10.0.2.2 {port}"), "hello from outside\n")
        thread.join(20)
        with open(os.path.join(STAGE, "bin", "sh"), "rb") as sh:
            self.assertEqual(got, [b"from pimix\n" + sh.read()])
        self.assertRegex(self.command("nc 10.0.2.2 1; echo $?"), r"^nc: 10.0.2.2 port 1: Connection refused\n1\n$")

    def test_a_connection_in(self):
        self.join()
        # -p before -l, as older versions of nc take it
        self.sim.send("nc -p 2000 -l > /tmp/got\r")
        time.sleep(1.0)
        payload = bytes(range(256)) * 400
        with socket.create_connection(("127.0.0.1", self.ports[2000]), timeout=10) as conn:
            conn.sendall(payload)
            conn.shutdown(socket.SHUT_WR)
            # nc ends, and so closes its end, when it has read all that was sent
            self.assertEqual(conn.recv(100), b"")
        self.sim.expect("(?m)" + PROMPT, timeout=30)
        self.assertEqual(self.command("wc -c < /tmp/got; cksum < /tmp/got"), f"{len(payload)}\n{cksum(payload)} {len(payload)}\n")


def cksum(data):
    """What the cksum command prints for these bytes."""
    table = []
    for i in range(256):
        c = i << 24
        for _ in range(8):
            c = ((c << 1) ^ 0x04c11db7) & 0xffffffff if c & 0x80000000 else (c << 1) & 0xffffffff
        table.append(c)
    crc = 0
    for byte in data:
        crc = ((crc << 8) & 0xffffffff) ^ table[(crc >> 24) ^ byte]
    n = len(data)
    while n:
        crc = ((crc << 8) & 0xffffffff) ^ table[(crc >> 24) ^ (n & 0xff)]
        n >>= 8
    return ~crc & 0xffffffff


class TelnetTest(NetworkCase):
    FORWARD = (23,)

    def session(self):
        conn = socket.create_connection(("127.0.0.1", self.ports[23]), timeout=10)
        self.addCleanup(conn.close)
        conn.settimeout(0.5)
        return conn

    def log_in(self, conn, password=ROOT_PASSWORD):
        """Answers login's two questions; returns all that came up to the shell's prompt."""
        text = self.read_until(conn, rb"login: $")
        conn.sendall(b"root\r\n")
        text += self.read_until(conn, rb"Password: $")
        conn.sendall(password.encode() + b"\r\n")
        return text + self.read_until(conn, rb"/root # $")

    def read_until(self, conn, pattern, timeout=20):
        """Reads until what has come matches; returns it all, or fails the test."""
        text = b""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if re.search(pattern, text):
                return text
            try:
                part = conn.recv(4096)
            except socket.timeout:
                continue
            if not part:
                break
            text += part
        self.fail(f"{pattern!r} did not come; this did: {text!r}")

    def test_a_shell_from_outside(self):
        self.join()
        self.serve("telnetd")
        # an account without a password cannot be entered from the network
        conn = self.session()
        self.read_until(conn, rb"login: $")
        conn.sendall(b"root\r\n")
        self.read_until(conn, rb"Password: $")
        conn.sendall(b"\r\n")
        self.read_until(conn, rb"Login incorrect\r\n\r\npimix login: $")
        conn.close()
        time.sleep(1.0)

        self.give_root_a_password()
        conn = self.session()
        # the client says how large its window is, and refuses what it is offered that it lacks
        conn.sendall(bytes([IAC, WILL, 31, IAC, SB, 31, 0, 100, 0, 30, IAC, SE, IAC, WILL, 24]))
        greeting = self.log_in(conn)
        # what was typed for the password was not sent back
        self.assertNotIn(ROOT_PASSWORD.encode(), greeting)
        self.assertTrue(greeting.startswith(bytes([IAC, WILL, 1, IAC, WILL, 3, IAC, DO, 3, IAC, DO, 31])), greeting)
        self.assertIn(bytes([IAC, DONT, 24]), greeting)
        self.assertIn(b"Welcome to Pimix.\r\n", greeting)

        conn.sendall(b"tty; stty size; echo $TERM\r\n")
        self.assertIn(b"\r\n/dev/pts/0\r\n30 100\r\nvt100\r\n", self.read_until(conn, rb"vt100\r\n/root # $"))
        self.assertRegex(self.command("ps | grep pts"), r"^root +\d+ +\d+ +\d+ S +pts/0 +\d+ +\S+ sh\n$")
        # the interrupt key reaches the program in the terminal's foreground
        conn.sendall(b"sleep 100\r\n")
        self.read_until(conn, rb"sleep 100\r\n$")
        conn.sendall(b"\x03")
        self.read_until(conn, rb"\^C\r\n/root # $")
        # a byte of 255 is sent twice, since alone it is how the protocol's own messages start
        conn.sendall(b"printf 'a\\377b\\n'\r\n")
        self.read_until(conn, rb"\r\na\xff\xffb\r\n/root # $")
        conn.sendall(b"exit\r\n")
        deadline = time.monotonic() + 10
        closed = False
        while not closed and time.monotonic() < deadline:
            try:
                closed = conn.recv(4096) == b""
            except socket.timeout:
                pass
        self.assertTrue(closed)
        self.assertEqual(self.command("ps | grep -c pts"), "0\n")

    def test_a_long_pipeline_beside_the_servers(self):
        """What a board without PSRAM has to have room for at once."""
        self.join()
        self.give_root_a_password()
        self.serve("telnetd")
        self.assertRegex(self.command("httpd &"), r"^\[2\] \d+\n$")
        conn = self.session()
        self.log_in(conn)
        want = f"{len(os.listdir(os.path.join(STAGE, 'bin')))}\n"
        self.assertEqual(self.command("ls /bin | cat | grep . | tr a-z A-Z | cat | wc -l"), want)
        conn.sendall(b"ls /bin | cat | grep . | tr a-z A-Z | cat | wc -l\r\n")
        self.read_until(conn, rb"\r\n" + want.strip().encode() + rb"\r\n/root # $")
        conn.close()

    def test_a_connection_that_is_dropped(self):
        self.join()
        self.give_root_a_password()
        self.serve("telnetd")
        # one at a time, so that the first is certain to be the one that gets pts/0
        first = self.session()
        self.log_in(first)
        second = self.session()
        self.log_in(second)
        first.sendall(b"sleep 300\r\n")
        self.read_until(first, rb"sleep 300\r\n$")
        self.assertEqual(self.command("ps | grep -c pts"), "3\n")
        first.close()
        time.sleep(1.5)
        # the shell and what it was running went with their terminal, and the other stayed
        self.assertRegex(self.command("ps | grep pts"), r"^root +\d+ +\d+ +\d+ S +pts/1 +\d+ +\S+ sh\n$")
        second.sendall(b"echo still $((6 * 7))\r\n")
        self.read_until(second, rb"still 42\r\n/root # $")

    def test_telnet_to_itself(self):
        self.give_root_a_password()
        self.serve("telnetd")
        self.sim.send("telnet 127.0.0.1\r")
        self.sim.expect(r"Connected to 127.0.0.1. Ctrl and \] together end the connection.\n(?s:.*)login: $", timeout=20)
        self.sim.send("root\r")
        self.sim.expect(r"Password: $", timeout=20)
        self.sim.send(ROOT_PASSWORD + "\r")
        self.sim.expect(r"Welcome to Pimix\.\r?\n(?s:.*)# $", timeout=20)
        self.sim.send("tty; echo inside $((6 * 7))\r")
        self.sim.expect(r"/dev/pts/0\r?\n+inside 42\r?\n+(?s:.*)# $", timeout=20)
        self.sim.send("\x1d")
        self.sim.expect(r"(?m)^Connection closed\.\n" + PROMPT, timeout=20)
        self.assertEqual(self.command("tty"), "/dev/ttyS0\n")
        self.assertRegex(self.command("telnet 127.0.0.1 99; echo $?"), r"^telnet: 127.0.0.1 port 99: Connection refused\n1\n$")


class NetstatTest(NetworkCase):
    FORWARD = (23,)

    def test_the_connections_and_the_ports_waited_on(self):
        self.assertEqual(self.command("ls /proc/net"), "tcp\nudp\n")
        self.join()
        self.serve("telnetd")
        self.add_user("ann")
        # a program of another user's waits for datagrams
        self.sim.send("su - ann\r")
        self.sim.expect(r"(?m)^/home/ann \$ $", timeout=20)
        self.sim.send("nc -l -u 5000 &\r")
        self.sim.expect(r"\[1\] \d+\n(?s:.*)/home/ann \$ $", timeout=20)
        self.sim.send("exit\r")
        self.sim.expect("(?m)" + PROMPT, timeout=20)
        with socket.create_connection(("127.0.0.1", self.ports[23]), timeout=10):
            time.sleep(1.0)
            tcp = self.command("cat /proc/net/tcp")
            self.assertRegex(tcp, r"^  sl  local_address rem_address   st tx_queue rx_queue .* uid  timeout inode\n")
            # Linux's layout: addresses as the bytes are held, ports in hex, and 0A for listening
            self.assertRegex(tcp, r"(?m)^   0: 00000000:0017 00000000:0000 0A 00000000:00000000 .*  +0 +0 0$")
            self.assertRegex(tcp, r"(?m)^   1: 0F02000A:0017 0202000A:[0-9A-F]{4} 01 ")

            # the terminal is wide enough for the queues
            self.assertEqual(self.command("stty size"), "24 80\n")
            self.assertRegex(self.command("netstat"),
                             r"^Proto Recv-Q Send-Q Local Address Foreign Address +State\n"
                             r"tcp +0 +0 10\.0\.2\.15:23 +10\.0\.2\.2:\d+ +ESTABLISHED\n$")
            waiting = self.command("netstat -le").splitlines()
            self.assertEqual(len(waiting), 4, waiting)
            self.assertRegex(waiting[0], r"^Proto Recv-Q Send-Q Local Address Foreign Address State +User$")
            self.assertRegex(waiting[1], r"^tcp +0 +0 0\.0\.0\.0:23 +0\.0\.0\.0:\* +LISTEN +root$")
            # DHCP's socket takes answers from any server
            self.assertEqual(sorted(re.sub(" +", " ", line) for line in waiting[2:]),
                             ["udp 0 0 0.0.0.0:5000 0.0.0.0:* ann", "udp 0 0 0.0.0.0:68 0.0.0.0:67 root"])
            self.assertEqual(self.command("netstat -at | grep -c tcp"), "2\n")
            # on a terminal as narrow as the PicoCalc's screen, the queues are left out
            self.command("stty cols 53")
            self.assertRegex(self.command("netstat -lt"),
                             r"^Proto Local Address Foreign Address State\ntcp +0\.0\.0\.0:23 +0\.0\.0\.0:\* +LISTEN\n$")
            self.command("stty cols 80")
        time.sleep(1.5)
        self.assertEqual(self.command("netstat -t"), "Proto Recv-Q Send-Q Local Address Foreign Address State\n")
        self.assertRegex(self.command("netstat -q; echo $?"), r"usage: netstat \[-atulen\]\n2\n$")

    def add_user(self, name):
        self.sim.send(f"adduser {name}\r")
        for question in ("New password: ", "Again: "):
            self.sim.expect(question + "$", timeout=30)
            self.sim.send(ROOT_PASSWORD + "\r")
        self.sim.expect(rf"(?m)^the password of {name} is changed\n" + PROMPT, timeout=30)


class Web(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        if self.path == "/moved":
            self.send_response(302)
            self.send_header("Location", "/hello.txt")
            self.end_headers()
        elif self.path == "/sub/moved?from=/x":
            # an address from the directory of the one asked for
            self.send_response(302)
            self.send_header("Location", "hello.txt")
            self.end_headers()
        else:
            super().do_GET()


class WebTest(NetworkCase):
    FORWARD = (80,)

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="pimix-web-")
        self.addCleanup(shutil.rmtree, self.dir, ignore_errors=True)
        self.ports = {port: free_port() for port in self.FORWARD}

    def test_wget_onto_the_card(self):
        web = os.path.join(self.dir, "web")
        os.mkdir(web)
        data = os.urandom(200000)
        with open(os.path.join(web, "big.bin"), "wb") as f:
            f.write(data)
        with open(os.path.join(web, "hello.txt"), "w") as f:
            f.write("hello from outside\n")
        os.mkdir(os.path.join(web, "sub"))
        with open(os.path.join(web, "sub", "hello.txt"), "w") as f:
            f.write("hello from below\n")
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), lambda *a: Web(*a, directory=web))
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)
        there = f"http://10.0.2.2:{server.server_address[1]}"

        image = os.path.join(self.dir, "card.img")
        _, second = partitioned(image)
        ext2(image, second)
        self.start(card=image)
        self.join()
        self.assertEqual(self.command(f"cd /mnt/sd; wget {there}/big.bin; echo $?; cd", timeout=120), "big.bin: 200000 bytes\n0\n")
        self.assertEqual(self.command("cksum < /mnt/sd/big.bin"), f"{cksum(data)} {len(data)}\n")
        self.assertEqual(self.command(f"wget -q -O - {there}/moved"), "hello from outside\n")
        self.assertEqual(self.command(f"wget -q -O - '{there}/sub/moved?from=/x'"), "hello from below\n")
        self.assertEqual(self.command(f"wget {there}/nothing; echo $?"), "wget: /nothing: the server answered 404\n1\n")
        self.assertRegex(self.command("wget http://10.0.2.2:1/x; echo $?"), r"^wget: 10.0.2.2 port 1: Connection refused\n1\n$")
        self.assertEqual(self.command("wget https://10.0.2.2/x"), "wget: https is not supported: https://10.0.2.2/x\n")
        self.sim.send("halt\r")
        self.sim.expect(r"The system has stopped\.\n")
        self.sim.close()
        self.assertEqual(ext2_file(image, second, "big.bin"), data)

    def test_httpd(self):
        self.start()
        self.join()
        self.assertEqual(self.command("mkdir -p /var/www/sub; echo '<h1>Pimix</h1>' > /var/www/index.html; "
                                      "cp /bin/sh /var/www/sub/sh.bin; echo plain > /var/www/sub/a.txt"), "")
        self.serve("httpd")
        here = f"http://127.0.0.1:{self.ports[80]}"
        with urllib.request.urlopen(here + "/", timeout=20) as page:
            self.assertEqual((page.status, page.headers["Content-Type"], page.read()), (200, "text/html", b"<h1>Pimix</h1>\n"))
        with open(os.path.join(STAGE, "bin", "sh"), "rb") as sh, urllib.request.urlopen(here + "/sub/sh.bin", timeout=30) as page:
            self.assertEqual(page.headers["Content-Type"], "application/octet-stream")
            self.assertEqual(page.read(), sh.read())
        with urllib.request.urlopen(here + "/sub/a%2Etxt?x=1", timeout=20) as page:
            self.assertEqual((page.headers["Content-Type"], page.read()), ("text/plain", b"plain\n"))
        # a directory without an index.html is listed, and reached with or without its slash
        with urllib.request.urlopen(here + "/sub", timeout=20) as page:
            listing = page.read().decode()
        self.assertIn('<li><a href="sh.bin">sh.bin</a></li>', listing)
        self.assertIn('<li><a href="a.txt">a.txt</a></li>', listing)
        # a name is not taken as part of the page, and its link leads to it
        self.assertEqual(self.command("echo odd > '/var/www/sub/<b>&\"x y'"), "")
        with urllib.request.urlopen(here + "/sub/", timeout=20) as page:
            listing = page.read().decode()
        self.assertIn('<li><a href="%3Cb%3E%26%22x%20y">&lt;b&gt;&amp;&quot;x y</a></li>', listing)
        with urllib.request.urlopen(here + "/sub/%3Cb%3E%26%22x%20y", timeout=20) as page:
            self.assertEqual(page.read(), b"odd\n")
        # nothing above the directory that is served can be asked for
        for path, status in (("/missing", 404), ("/../etc/passwd", 400), ("/sub/%2e%2e/%2e%2e/etc/passwd", 400),
                             ("/sub/a.txt%00.html", 400)):
            with self.assertRaises(urllib.error.HTTPError) as refused:
                urllib.request.urlopen(here + path, timeout=20)
            self.assertEqual(refused.exception.code, status, path)
        request = urllib.request.Request(here + "/index.html", method="POST", data=b"x")
        with self.assertRaises(urllib.error.HTTPError) as refused:
            urllib.request.urlopen(request, timeout=20)
        self.assertEqual(refused.exception.code, 405)
        self.assertEqual(self.command("wget -q -O - http://127.0.0.1/sub/a.txt"), "plain\n")


class FtpTest(NetworkCase):
    FORWARD = (21,)

    @needs("large_tmp")
    def test_ftp_to_itself(self):
        self.give_root_a_password()
        self.serve("ftpd")
        self.assertEqual(self.command("mkdir /tmp/there /tmp/here; cp /bin/sh /tmp/there/sh.bin; echo one > /tmp/there/note"), "")
        # with its commands coming from a script, the password it asks for is the script's first line
        script = ROOT_PASSWORD + r"\ncd /tmp/there\npwd\nget sh.bin\ncat note\nput sh.bin copy.bin\nmkdir d\nmv note d/note2\nrm nothing\nls d\nquit\n"
        self.assertRegex(self.command(f"cd /tmp/here; printf '{script}' | ftp 127.0.0.1; echo $?; cd", timeout=120),
                         r'^Password: 257 "/tmp/there"\none\nftp: rm nothing: the server refused \(550\)\n'
                         r"-rw-r--r-- +1 0 +0 +4 \w+ \d+ \d+:\d+ note2\n1\n$")
        self.assertEqual(self.command("cmp /tmp/here/sh.bin /bin/sh && cmp /tmp/there/copy.bin /bin/sh; echo $?; ls /tmp/there"),
                         "0\ncopy.bin\nd\nsh.bin\n")
        self.assertRegex(self.command("ftp 127.0.0.1 99; echo $?"), r"^ftp: 127.0.0.1 port 99: Connection refused\n1\n$")
        self.assertEqual(self.command("echo not-it | ftp 127.0.0.1; echo $?", timeout=60),
                         "Password: ftp: 127.0.0.1 does not let root in (530)\n1\n")
        self.assertEqual(self.command("echo | ftp -u anonymous 127.0.0.1; echo $?", timeout=60),
                         "ftp: 127.0.0.1 does not let anonymous in (530)\n1\n")

    @needs("large_tmp")
    def test_ftpd_from_outside(self):
        self.join()
        self.serve("ftpd")
        self.assertEqual(self.command("mkdir /tmp/there; cp /bin/sh /tmp/there/sh.bin"), "")
        with open(os.path.join(STAGE, "bin", "sh"), "rb") as f:
            sh = f.read()
        ftp = ftplib.FTP()
        ftp.connect("127.0.0.1", self.ports[21], timeout=30)
        self.addCleanup(ftp.close)
        self.assertEqual(ftp.getwelcome(), "220 Pimix ftpd")
        # nothing is done for someone who has not said who they are, nor for root without a password
        with self.assertRaises(ftplib.error_perm):
            ftp.pwd()
        with self.assertRaises(ftplib.error_perm):
            ftp.login("root", "")
        self.give_root_a_password()
        self.assertEqual(ftp.login("root", ROOT_PASSWORD), "230 Welcome, root")
        ftp.cwd("/tmp/there")
        self.assertEqual(ftp.pwd(), "/tmp/there")
        lines = []
        ftp.retrlines("LIST", lines.append)
        self.assertEqual(len(lines), 1)
        self.assertRegex(lines[0], rf"^-rwxr-xr-x +1 0 +0 +{len(sh)} \w+ \d+ \d+:\d+ sh.bin$")
        got = io.BytesIO()
        ftp.retrbinary("RETR sh.bin", got.write)
        self.assertEqual(got.getvalue(), sh)
        self.assertEqual(ftp.size("sh.bin"), len(sh))
        data = os.urandom(150000)
        ftp.storbinary("STOR up.bin", io.BytesIO(data))
        self.assertEqual(self.command("cksum < /tmp/there/up.bin"), f"{cksum(data)} {len(data)}\n")
        ftp.rename("up.bin", "moved.bin")
        ftp.mkd("made")
        self.assertEqual(sorted(ftp.nlst()), ["made", "moved.bin", "sh.bin"])
        ftp.delete("moved.bin")
        ftp.rmd("made")
        with self.assertRaises(ftplib.error_perm):
            ftp.retrbinary("RETR missing", got.write)
        ftp.quit()
        time.sleep(1.5)
        # the copy of ftpd that served the connection has ended and been collected
        self.assertEqual(self.command("ls /tmp/there; ps | grep -c ftpd"), "sh.bin\n1\n")


class ClockTest(NetworkCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="pimix-net-")
        self.addCleanup(shutil.rmtree, self.dir, ignore_errors=True)
        self.ports = {}

    def test_the_time_from_a_server(self):
        server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        server.bind(("127.0.0.1", 0))
        self.addCleanup(server.close)

        def serve():
            while True:
                try:
                    _, who = server.recvfrom(100)
                except OSError:
                    return
                # 2030-01-02 03:04:05 UTC, counted from 1900 as the protocol does
                seconds = 1893553445 + 2208988800
                server.sendto(struct.pack("!BBBb11I", 0x24, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, seconds, 0, seconds, 0), who)

        threading.Thread(target=serve, daemon=True).start()
        port = server.getsockname()[1]
        self.start()
        self.join()
        self.assertEqual(self.command(f"ntpdate -q -p {port} 10.0.2.2; date +%Y"),
                         "2030-01-02 03:04:05 UTC from 10.0.2.2\n2026\n")
        self.assertEqual(self.command(f"ntpdate -p {port} 10.0.2.2; date '+%Y-%m-%d %H:%M'"),
                         "2030-01-02 03:04:05 UTC from 10.0.2.2, and the clock is set\n2030-01-02 03:04\n")
        self.assertEqual(self.command(f"ntpdate -p {free_port()} 10.0.2.2; echo $?", timeout=120),
                         "ntpdate: 10.0.2.2 does not answer\n1\n")

    def test_what_a_card_remembers(self):
        # the card has an /etc of its own, which is the system's with a network to join
        tree = os.path.join(self.dir, "files")
        shutil.copytree(os.path.join(STAGE, "etc"), os.path.join(tree, "etc"))
        with open(os.path.join(tree, "etc", "wifi.conf"), "w") as f:
            f.write(f"ssid={NETWORK}\nkey={KEY}\nsecurity=wpa2\n")
        with open(os.path.join(tree, "etc", "rc.network"), "w") as f:
            f.write("wifi up 2> /dev/null && echo joined > /tmp/joined\n")
        os.makedirs(os.path.join(tree, "var", "lib"))
        # the time of a shutdown in 2033
        with open(os.path.join(tree, "var", "lib", "clock"), "w") as f:
            f.write("2000000000\n")
        image = os.path.join(self.dir, "card.img")
        _, second = partitioned(image)
        ext2(image, second, tree)
        self.start(card=image)
        # what the kernel says of the join is on lines of its own, before the first prompt or
        # after it
        deadline = time.monotonic() + 30
        while not re.search(rf"(?m)^{re.escape(JOINED)}", self.sim.output):
            self.assertLess(time.monotonic(), deadline, "the kernel did not say the network was joined")
            time.sleep(0.5)
        deadline = time.monotonic() + 30
        while self.command("cat /tmp/joined 2> /dev/null") != "joined\n":
            self.assertLess(time.monotonic(), deadline, "the remembered network was not joined")
            time.sleep(0.5)
        self.assertRegex(self.command("wifi"), rf'^joined: "{NETWORK}"')
        # the clock was behind the time of the last shutdown, and was put forward to it
        self.assertEqual(self.command("date +%Y"), "2033\n")
        self.sim.send("halt\r")
        self.sim.expect(r"The system has stopped\.\n")
        self.sim.close()
        self.assertGreaterEqual(int(ext2_file(image, second, "var/lib/clock")), 2000000000)


if __name__ == "__main__":
    unittest.main()
