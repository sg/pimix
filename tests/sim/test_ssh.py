"""ssh and dropbearkey, against OpenSSH's server on this machine."""

import getpass
import os
import re
import shutil
import subprocess
import tempfile
import time
import unittest

from test_network import PROMPT, NetworkCase, free_port

SSHD = "/usr/sbin/sshd"
USER = getpass.getuser()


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


if __name__ == "__main__":
    unittest.main()
