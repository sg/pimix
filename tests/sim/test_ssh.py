"""ssh and dropbearkey against OpenSSH's server on this machine, and sshd against its client."""

import contextlib
import fcntl
import getpass
import os
import pty
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import termios
import time
import unittest

from board import BOARD
from test_log import WRITE, card_with
from test_network import PROMPT, NetworkCase, free_port

SSHD = "/usr/sbin/sshd"
USER = getpass.getuser()
PASSWORD = "wonder7"


@unittest.skipUnless(os.path.exists(SSHD), "needs OpenSSH's sshd")
class SshTest(NetworkCase):
    def setUp(self):
        super().setUp()
        self.join()
        self.dir = tempfile.mkdtemp(prefix="pimix-ssh-")
        self.addCleanup(shutil.rmtree, self.dir, ignore_errors=True)
        self.port = free_port()
        self.make_host_key("ed25519")

    def make_host_key(self, kind):
        path = os.path.join(self.dir, "host")
        for name in (path, path + ".pub"):
            if os.path.exists(name):
                os.remove(name)
        subprocess.run(["ssh-keygen", "-q", "-t", kind, "-N", "", "-f", path], check=True)

    def serve_ssh(self, *settings):
        """Starts a server that lets in this user, by the keys in the file `authorized`."""
        config = os.path.join(self.dir, "config")
        with open(config, "w") as f:
            f.write("\n".join((*settings, f"Port {self.port}", "ListenAddress 127.0.0.1", f"HostKey {self.dir}/host",
                               f"AuthorizedKeysFile {self.dir}/authorized", "StrictModes no", "UsePAM no", "PidFile none",
                               "PrintMotd no", "PrintLastLog no", "PermitUserRC no", "")))
        with open(os.path.join(self.dir, "log"), "w") as log:
            server = subprocess.Popen([SSHD, "-D", "-e", "-f", config], stderr=log)
        self.addCleanup(server.wait)
        self.addCleanup(server.terminate)
        deadline = time.monotonic() + 10
        while "Server listening" not in self.server_log():
            self.assertIsNone(server.poll(), self.server_log())
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.05)
        return server

    def server_log(self):
        with open(os.path.join(self.dir, "log")) as f:
            return f.read()

    def make_key(self, *options, path="/root/.ssh/id_dropbear"):
        """Makes a key on Pimix and has the server take it; returns what dropbearkey said."""
        said = self.command(f"dropbearkey -f {path} {' '.join(options)}")
        with open(os.path.join(self.dir, "authorized"), "w") as f:
            f.write(re.search(r"(?m)^(ssh|ecdsa)-\S+ \S+", said).group(0) + "\n")
        return said

    def ssh(self, rest="", options="-y"):
        return f"ssh {options} -p {self.port} {USER}@10.0.2.2 {rest}".strip()

    def test_keys_and_commands(self):
        self.command("mkdir -p /root/.ssh")
        # what is made when no kind is asked for; an RSA key takes minutes
        for kind, name in (("", "ecdsa-sha2-nistp384"), ("-t ed25519", "ssh-ed25519")):
            with self.subTest(kind=kind):
                self.command("rm -f /root/.ssh/id_dropbear*")
                said = self.make_key(kind)
                public = self.command("cat /root/.ssh/id_dropbear.pub")
                self.assertTrue(public.startswith(name + " "), public)
                self.assertIn(public, said)
                self.assertRegex(self.command("ls -l /root/.ssh/id_dropbear"), "^-rw------- ")
                server = self.serve_ssh()
                # the exit status is the command's
                self.assertRegex(self.command(self.ssh("'echo out; echo err >&2; exit 3' 2>/dev/null") + "; echo $?"),
                                 r"^out\n3\n$")
                server.terminate()
                server.wait()

        # more than a pipe holds, each way
        self.serve_ssh()
        self.assertEqual(self.command(self.ssh("'head -c 300000 /dev/zero' 2>/dev/null | wc -c")).strip(), "300000")
        self.assertEqual(self.command("dd if=/dev/zero bs=1000 count=200 2>/dev/null | " + self.ssh("'wc -c' 2>/dev/null")).strip(),
                         "200000")

    def test_who_the_server_is(self):
        self.command("mkdir -p /root/.ssh")
        self.make_key("-t", "ed25519")
        self.serve_ssh()
        line = self.ssh("'echo in'", options="")
        self.sim.send(line + "\r")
        self.sim.expect(r"Do you want to continue connecting\? \(y/n\) ?$", timeout=30)
        self.sim.send("n\r")
        self.sim.expect("(?m)" + PROMPT, timeout=20)
        self.sim.send(line + "\r")
        self.sim.expect(r"Do you want to continue connecting\? \(y/n\) ?$", timeout=30)
        self.sim.send("y\r")
        self.sim.expect(r"(?m)^in\n" + PROMPT, timeout=30)
        # it is not asked about again, and another key in its place is refused
        self.assertEqual(self.command(line), "in\n")
        self.make_host_key("ed25519")
        self.port = free_port()
        self.serve_ssh()
        said = self.command(self.ssh("'echo in'", options="") + "; echo $?")
        self.assertIn("host key mismatch", said)
        self.assertNotIn("\nin\n", said)
        self.assertTrue(said.endswith("\n1\n"), said)

    def test_a_session(self):
        self.command("mkdir -p /root/.ssh")
        self.make_key("-t", "ed25519")
        self.serve_ssh("ForceCommand /bin/sh")
        self.command("stty cols 53 rows 40")
        modes = self.command("stty")
        self.sim.send(self.ssh() + "\r")
        self.sim.expect(r"\$ $", timeout=30)
        self.sim.send("PS1='far> '; stty size; echo $TERM\r")
        self.sim.expect(r"(?m)^40 53\n\S+\nfar> $", timeout=20)
        # the keys that stop a program are the other machine's while the session lasts
        self.sim.send("sleep 60\r")
        time.sleep(1)
        self.sim.send("\x03")
        self.sim.expect(r"\^C\n(?s:.*)far> $", timeout=10)
        self.sim.send("exit 5\r")
        self.sim.expect("(?m)" + PROMPT, timeout=20)
        # and the terminal is as it was
        self.assertEqual(self.command("echo $?; stty"), "5\n" + modes)

    def test_scp(self):
        # on a small board scp and ssh leave no memory for the server's key to be kept in, so /root is on a card
        self.sim.close()
        self.start(card_with(self.dir, "root"))
        self.join()
        self.command("mkdir -p /root/.ssh")
        self.make_key("-t", "ed25519")
        self.serve_ssh()
        # the first time, it asks as ssh does
        there = f"{USER}@10.0.2.2:{self.dir}"
        self.command("echo hello > /tmp/one; chmod 640 /tmp/one; touch -d 2004-11-09T12:00:00Z /tmp/one")
        self.sim.send(f"scp -p -P {self.port} /tmp/one {there}/\r")
        self.sim.expect(r"continue connecting\? \(y/n\) ?$", timeout=30)
        self.sim.send("y\r")
        # how far it has got is shown on one line, as wide as the terminal
        self.sim.expect(r"(?m)one +100% +6 +[\d.]+[KM]?B/s +00:00[^\n]*\n" + PROMPT, timeout=30)
        with open(os.path.join(self.dir, "one")) as f:
            self.assertEqual(f.read(), "hello\n")
        self.assertEqual(os.stat(f.name).st_mode & 0o777, 0o640)
        self.assertEqual(time.gmtime(os.stat(f.name).st_mtime)[:5], (2004, 11, 9, 12, 0))

        scp = f"scp -q -P {self.port}"
        large = os.urandom(300001)
        with open(os.path.join(self.dir, "large"), "wb") as f:
            f.write(large)
        self.assertEqual(self.command(f"{scp} {there}/large /tmp; {scp} /tmp/large {there}/back; echo $?"), "0\n")
        with open(os.path.join(self.dir, "back"), "rb") as f:
            self.assertEqual(f.read(), large)
        self.command("mkdir -p /tmp/branch/a/b/c /tmp/branch/empty; echo deep > /tmp/branch/a/b/c/file; echo two > /tmp/branch/two")
        self.assertEqual(self.command(f"{scp} -r /tmp/branch {there}/; {scp} -r {there}/branch /tmp/again; echo $?"), "0\n")
        self.assertEqual(self.command("cd /tmp; find branch | wc -l; find again | wc -l; cat again/a/b/c/file"), "7\n7\ndeep\n")
        self.assertEqual(self.command(f"mkdir /tmp/few; {scp} '{there}/{{one,branch/tw*}}' /tmp/few; ls /tmp/few"), "one\ntwo\n")
        # more than one from here, or a copy that does not leave this machine
        self.assertEqual(self.command(f"cd /tmp; {scp} one branch/two {there}/branch/empty; scp one three; cat three"), "hello\n")
        self.assertEqual(sorted(os.listdir(os.path.join(self.dir, "branch", "empty"))), ["one", "two"])

        for line, why in ((f"{scp} {there}/nothing /tmp", "No such file"), (f"{scp} /tmp/nothing {there}/", "No such file"),
                          (f"{scp} /tmp/branch {there}/", "not a regular file"),
                          (f"{scp} {there}/one {there}/large /tmp/one", "Not a directory"),
                          (f"{scp} -r {there}/branch /tmp/again", "must not already exist"),
                          (f"scp -P {free_port()} /tmp/one {there}/", "Connection refused")):
            with self.subTest(line=line):
                said = self.command(line + "; echo $?")
                self.assertIn(why, said)
                self.assertTrue(said.endswith("\n1\n"), said)
        self.assertNotRegex(self.command("ps"), " (scp|ssh)$")

    def test_what_is_refused(self):
        self.assertRegex(self.command(f"ssh -p {self.port} {USER}@10.0.2.2; echo $?"), r"Connection refused\n1\n$")
        modes = self.command("stty")
        # the server has no way to check a password here, but it is asked for, and not shown
        self.serve_ssh("PasswordAuthentication yes")
        self.sim.send(self.ssh("true") + "\r")
        self.sim.expect(r"password: $", timeout=30)
        self.sim.send("not-the-one\r")
        said = self.sim.expect(r"(?s)(.*?)password: $", timeout=30).group(1)
        self.assertNotIn("not-the-one", said)
        self.sim.send("\x03")
        self.sim.expect("(?m)" + PROMPT, timeout=20)
        self.assertEqual(self.command("stty"), modes)


@unittest.skipUnless(shutil.which("ssh"), "needs OpenSSH's ssh")
class SshdCase(NetworkCase):
    """Starts sshd, and connects to it."""
    FORWARD = (22,)

    def setUp(self):
        super().setUp()
        self.join()
        self.dir = tempfile.mkdtemp(prefix="pimix-sshd-")
        self.addCleanup(shutil.rmtree, self.dir, ignore_errors=True)
        with open(self.path("ask"), "w") as f:
            f.write('#!/bin/sh\necho "$ANSWER"\n')
        os.chmod(self.path("ask"), 0o700)
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", self.path("key")], check=True)
        with open(self.path("key.pub")) as f:
            self.public = " ".join(f.read().split()[:2])

    def path(self, name):
        return os.path.join(self.dir, name)

    def set_password(self, start, password):
        self.sim.send(start + "\r")
        for question in ("New password: ", "Again: "):
            self.sim.expect(question + "$", timeout=20)
            self.sim.send(password + "\r")
        self.sim.expect("(?m)" + PROMPT, timeout=30)

    def serve(self, command):
        self.assertRegex(self.command(command + " &"), r"^\[\d\] \d+\n")
        time.sleep(0.5)

    def take_key(self, home):
        self.assertEqual(self.command(f"mkdir -p {home}/.ssh"), "")
        self.assertEqual(self.command(f"echo '{self.public}' > {home}/.ssh/authorized_keys"), "")

    def start_sshd(self, options=""):
        # the first start makes the machine's key and shows it, which would get in among the commands
        self.serve(f"sshd {options} > /tmp/sshd 2>&1")
        deadline = time.monotonic() + 20
        while self.command("ls /etc/ssh_host_key 2>/dev/null") != "/etc/ssh_host_key\n":
            self.assertLess(time.monotonic(), deadline)

    def client(self, user, *options, password=None):
        """The start of a command line, and the environment it is to have."""
        line = ["ssh", "-F", "none", "-p", str(self.ports[22]), "-o", "StrictHostKeyChecking=accept-new",
                "-o", f"UserKnownHostsFile={self.path('known')}", "-o", "NumberOfPasswordPrompts=1",
                "-o", "IdentityAgent=none", "-o", "IdentitiesOnly=yes"]
        if password is None:
            line += ["-i", self.path("key"), "-o", "PreferredAuthentications=publickey"]
        else:
            line += ["-o", "PreferredAuthentications=password", "-o", "PubkeyAuthentication=no"]
        env = dict(os.environ, SSH_ASKPASS=self.path("ask"), SSH_ASKPASS_REQUIRE="force", ANSWER=password or "", TERM="vt100")
        return line + list(options) + [f"{user}@127.0.0.1"], env

    def run_ssh(self, user, command, *options, password=None, data=b""):
        line, env = self.client(user, *options, password=password)
        return subprocess.run(line + [command], env=env, input=data, capture_output=True, timeout=60)

    def refused(self, *args, **kwargs):
        done = self.run_ssh(*args, **kwargs)
        self.assertEqual((done.returncode, done.stdout), (255, b""))
        self.assertIn(b"Permission denied", done.stderr)
        # it is kept waiting for a while, and takes memory and a place until it ends
        deadline = time.monotonic() + 20
        while "dropbear" in self.command("ps"):
            self.assertLess(time.monotonic(), deadline)

    def session(self, user, size=(30, 100)):
        """Logs in at a terminal of the size given; returns the process and the terminal's other end."""
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", *size, 0, 0))
        line, env = self.client(user)
        process = subprocess.Popen(line, env=env, stdin=slave, stdout=slave, stderr=slave, start_new_session=True,
                                   preexec_fn=lambda: fcntl.ioctl(0, termios.TIOCSCTTY, 0))
        os.close(slave)
        self.addCleanup(os.close, master)
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)
        return process, master

    def read_until(self, master, pattern, timeout=30):
        text, deadline = "", time.monotonic() + timeout
        while time.monotonic() < deadline:
            if select.select([master], [], [], 0.2)[0]:
                with contextlib.suppress(OSError):
                    text += os.read(master, 4096).decode(errors="replace")
            # without what colours the prompt and asks for the cursor's place
            plain = re.sub(r"\x1b(\[[0-9;?]*[A-Za-z]|[78])", "", text)
            if re.search(pattern, plain):
                return plain
        self.fail(f"{pattern!r} did not come; this did: {text!r}")


class SshdTest(SshdCase):
    def test_who_is_let_in(self):
        self.set_password("adduser bob", PASSWORD)
        self.start_sshd()
        self.assertRegex(self.command("ls -l /etc/ssh_host_key"), "^-rw------- +1 root ")
        self.assertRegex(self.command("cat /tmp/sshd"), r"(?m)^Fingerprint: SHA256:")
        done = self.run_ssh("bob", "id; pwd; echo $PATH; echo oops >&2; exit 7", password=PASSWORD)
        self.assertEqual((done.returncode, done.stdout.decode()),
                         (7, "uid=1000(bob) gid=1000(bob) groups=1000(bob)\n/home/bob\n/bin:/usr/bin\n"), done.stderr)
        self.assertIn(b"oops\n", done.stderr)
        # what goes over the network is handled as the user and no longer as root
        server = re.search(r"(?m)^bob( +\S+){5} +(\d+) .* dropbear$", self.run_ssh("bob", "ps", password=PASSWORD).stdout.decode())
        # with little memory it must leave some for the shell and what is run in it
        self.assertTrue(server and (BOARD.memory > 1024 or int(server.group(2)) <= 72), server)
        self.refused("bob", "id", password="not-the-one")
        self.refused("nobody", "id", password="")
        self.refused("mallory", "id", password=PASSWORD)
        # root has no password, and so is open to whoever holds the PicoCalc and not to the network
        self.refused("root", "id", password="")

        self.refused("bob", "id")
        # a file that only root can read is not read for bob
        self.take_key("/root")
        self.command("chmod 600 /root/.ssh/authorized_keys; mkdir -p /home/bob/.ssh; chown bob /home/bob/.ssh; "
                     "ln -s /root/.ssh/authorized_keys /home/bob/.ssh/authorized_keys; chmod 711 /root /root/.ssh")
        self.refused("bob", "id")
        self.command("rm /home/bob/.ssh/authorized_keys")
        self.take_key("/home/bob")
        self.assertEqual(self.run_ssh("bob", "id -un").stdout, b"bob\n")
        self.assertEqual(self.run_ssh("root", "id -un").stdout, b"root\n")
        # nor one that others could have written in
        self.command("chmod 666 /home/bob/.ssh/authorized_keys")
        self.refused("bob", "id")

    def test_what_is_turned_off(self):
        self.set_password("passwd", PASSWORD)
        self.take_key("/root")
        self.start_sshd()
        self.assertEqual(self.run_ssh("root", "id -un", password=PASSWORD).stdout, b"root\n")
        self.command("kill %1")
        # the machine is known by the same key after sshd is started again
        self.start_sshd("-s")
        self.refused("root", "id", password=PASSWORD)
        self.assertEqual(self.run_ssh("root", "id -un").stdout, b"root\n")
        self.command("kill %2")
        self.start_sshd("-w")
        self.refused("root", "id")
        self.refused("root", "id", password=PASSWORD)

    def test_what_is_logged(self):
        self.sim.close()
        self.start(card_with(self.dir))
        self.join()
        self.take_key("/root")
        self.set_password("adduser bob", PASSWORD)
        self.start_sshd()
        self.refused("bob", "id", password="not-the-one")
        self.assertEqual(self.run_ssh("bob", "id -un", password=PASSWORD).stdout, b"bob\n")
        self.assertEqual(self.run_ssh("root", "id -un").stdout, b"root\n")
        time.sleep(1)
        self.command(WRITE)
        said = self.command("cut -d ' ' -f 3- /var/log/auth")
        self.assertRegex(said, r"(?m)^sshd\[\d+\]: Child connection from [\d.]+:\d+$")
        self.assertRegex(said, r"(?m)^sshd\[\d+\]: Bad password attempt for 'bob' from [\d.]+:\d+$")
        self.assertRegex(said, r"(?m)^sshd\[\d+\]: Password auth succeeded for 'bob' from [\d.]+:\d+$")
        self.assertRegex(said, r"(?m)^sshd\[\d+\]: Pubkey auth succeeded for 'root' with .* from [\d.]+:\d+$")
        self.assertRegex(said, r"(?m)^sshd\[\d+\]: Exit \(root\) from ")
        self.assertIn("sshd: waiting on port 22\n", self.command("cat /var/log/messages"))

    def test_much_data(self):
        self.take_key("/root")
        self.start_sshd()
        data = os.urandom(300000)
        self.assertEqual(self.run_ssh("root", "cat > /tmp/copy; wc -c < /tmp/copy", data=data).stdout.strip(), b"300000")
        self.assertEqual(self.run_ssh("root", "cat /tmp/copy").stdout, data)

    def test_a_session(self):
        self.set_password("adduser bob", PASSWORD)
        self.take_key("/home/bob")
        self.start_sshd()
        process, master = self.session("bob")
        self.assertIn("Welcome to Pimix.\r\n", self.read_until(master, r"/home/bob \$ $"))
        os.write(master, b"stty size; echo $TERM; tty; ls -l /dev/pts/0\r")
        self.assertRegex(self.read_until(master, r"crw.*pts/0\r\n(?s:.*)\$ $"),
                         r"\r\n30 100\r\nvt100\r\n/dev/pts/0\r\ncrw------- +1 bob +bob .* /dev/pts/0\r\n")
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 53, 0, 0))
        process.send_signal(signal.SIGWINCH)
        time.sleep(1)
        os.write(master, b"stty size\r")
        self.read_until(master, r"\r\n40 53\r\n(?s:.*)\$ $")
        os.write(master, b"sleep 60\r")
        time.sleep(1)
        os.write(master, b"\x03")
        self.read_until(master, r"\^C\r\n(?s:.*)\$ $")
        os.write(master, b"exit 5\r")
        self.assertEqual(process.wait(timeout=20), 5)

        # when a connection drops, what ran on its terminal goes with it
        process, master = self.session("bob")
        self.read_until(master, r"/home/bob \$ $")
        os.write(master, b"sleep 300\r")
        self.read_until(master, r"sleep 300\r\n")
        self.assertRegex(self.command("ps"), r"(?m)^bob .* sleep$")
        process.kill()
        time.sleep(2)
        self.assertNotIn("\nbob ", self.command("ps"))
        # the terminal is its next user's, whoever had it last
        self.take_key("/root")
        process, master = self.session("root")
        self.read_until(master, r"/root # $")
        os.write(master, b"ls -l /dev/pts/0\r")
        self.read_until(master, r"crw------- +1 root +root .* /dev/pts/0\r\n")

    def test_too_many(self):
        self.start_sshd()
        waiting = []
        for _ in range(8):
            conn = socket.create_connection(("127.0.0.1", self.ports[22]), timeout=20)
            self.addCleanup(conn.close)
            said = conn.recv(100)
            if not said.startswith(b"SSH-2.0-"):
                break
            waiting.append(conn)
        self.assertEqual((len(waiting), said), (4 if BOARD.memory > 1024 else 2, b"sshd: too many are connected\r\n"))
        # and there is memory left to go on working with
        self.assertEqual(self.command("id -un"), "root\n")
        for conn in waiting:
            conn.close()
        time.sleep(4)
        conn = socket.create_connection(("127.0.0.1", self.ports[22]), timeout=20)
        self.assertTrue(conn.recv(100).startswith(b"SSH-2.0-"))
        conn.close()


if __name__ == "__main__":
    unittest.main()
