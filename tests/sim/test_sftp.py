"""sftp-server, through sshd: with OpenSSH's sftp and scp, and with requests that they do not make."""

import os
import re
import struct
import subprocess
import time
import unittest

from board import BOARD
from test_log import card_with
from test_ssh import PASSWORD, SshdCase

(INIT, VERSION, OPEN, CLOSE, READ, WRITE, LSTAT, FSTAT, SETSTAT, FSETSTAT, OPENDIR, READDIR, REMOVE, MKDIR, RMDIR,
 REALPATH, STAT, RENAME, READLINK, SYMLINK) = range(1, 21)
STATUS, HANDLE, DATA, NAME, ATTRS = range(101, 106)
EXTENDED, EXTENDED_REPLY = 200, 201
OK, END, NO_SUCH_FILE, DENIED, FAILURE, BAD_MESSAGE, UNSUPPORTED = 0, 1, 2, 3, 4, 5, 8


def u32(*numbers):
    return struct.pack(f">{len(numbers)}I", *numbers)


def text(value):
    data = value if isinstance(value, bytes) else value.encode()
    return u32(len(data)) + data


class Client:
    """The protocol, a request and an answer at a time."""

    def __init__(self, process):
        self.process = process
        self.id = 0
        self.send(INIT, u32(3))
        kind, body = self.receive()
        assert kind == VERSION and body[:4] == u32(3), (kind, body)

    def send(self, kind, body):
        self.process.stdin.write(u32(len(body) + 1) + bytes([kind]) + body)
        self.process.stdin.flush()

    def receive(self):
        head = self.process.stdout.read(5)
        assert len(head) == 5, self.process.wait(timeout=10)
        return head[4], self.process.stdout.read(struct.unpack(">I", head[:4])[0] - 1)

    def ask(self, kind, *parts):
        """Returns the kind of answer and what is in it, which for a status is the number alone."""
        self.id += 1
        self.send(kind, u32(self.id) + b"".join(parts))
        answer, body = self.receive()
        assert body[:4] == u32(self.id), (self.id, body)
        return (STATUS, struct.unpack(">I", body[4:8])[0]) if answer == STATUS else (answer, body[4:])

    def open(self, path, how, *, kind=OPEN):
        answer, handle = self.ask(kind, text(path), *([u32(how, 0)] if kind == OPEN else []))
        assert answer == HANDLE, (answer, handle)
        return handle


class SftpTest(SshdCase):
    def setUp(self):
        super().setUp()
        # there is too little memory on a small board for these files
        self.sim.close()
        self.start(card_with(self.dir, "home"))
        self.join()
        self.set_password("adduser bob", PASSWORD)
        self.take_key("/home/bob")
        self.command("chown -R bob:bob /home/bob/.ssh")
        self.start_sshd()

    def options(self):
        """What sftp and scp are given, which is what ssh is but for how the port is asked for."""
        line, _ = self.client("bob")
        return ["-P" if part == "-p" else part for part in line[1:-1]]

    def run_client(self, *line, data=b""):
        return subprocess.run(line, input=data, capture_output=True, timeout=100)

    def sftp(self, *commands, fails=False):
        done = self.run_client("sftp", "-q", "-b", "-", *self.options(), "bob@127.0.0.1", data="\n".join(commands).encode())
        self.assertEqual(done.returncode != 0, fails, (done.stdout, done.stderr))
        return re.sub(r"(?m)^sftp> .*\n", "", done.stdout.decode()) + (done.stderr.decode() if fails else "")

    def make(self, name, data):
        with open(self.path(name), "wb") as f:
            f.write(data)
        return self.path(name)

    def read(self, name):
        with open(self.path(name), "rb") as f:
            return f.read()

    def speak(self):
        line, env = self.client("bob")
        process = subprocess.Popen([*line, "-s", "sftp"], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.DEVNULL)
        self.addCleanup(process.wait)
        self.addCleanup(process.stdout.close)
        self.addCleanup(process.kill)
        self.addCleanup(process.stdin.close)
        return Client(process)

    def test_sftp(self):
        data = os.urandom(300001)
        there = self.make("there", data)
        os.chmod(there, 0o751)
        os.utime(there, (1000000000, 1100000000))
        self.assertEqual(self.sftp("pwd"), "Remote working directory: /home/bob\n")
        self.sftp("mkdir some", "cd some", f"put -p {there} 'a file'", "ln -s 'a file' link", "ln 'a file' twin",
                  f"get -p 'a file' {self.path('back')}")
        self.assertEqual(self.read("back"), data)
        self.assertEqual(int(os.stat(self.path("back")).st_mtime), 1100000000)
        self.assertRegex(self.command("cd /home/bob/some; ls -l; cmp 'a file' twin"),
                         r"(?m)^-rwxr-x--x +2 bob +bob +300001 Nov 09 +2004 a file\n"
                         r"lrwxrwxrwx +1 bob .* link -> a file\n-rwxr-x--x +2 bob .* twin\n$")
        # what is shown to the user is made here
        listing = self.sftp("ls -l some")
        self.assertRegex(listing, r"(?m)^-rwxr-x--x +2 bob +bob +300001 Nov 09 +2004 a file$")
        self.assertRegex(listing, r"(?m)^lrwxrwxrwx +1 bob +bob +6 \w{3} \d\d [\d: ]+ link$")
        self.assertRegex(self.sftp("df -h some"), r"%")

        # one that stopped halfway goes on from there, each way
        self.command("cd /home/bob/some; head -c 100000 twin > part; chown bob part")
        with open(self.path("back"), "r+b") as f:
            f.truncate(77777)
        self.sftp(f"reput {there} some/part", f"reget some/twin {self.path('back')}")
        self.assertEqual(self.read("back"), data)
        self.assertEqual(self.command("cd /home/bob/some; cmp part twin && echo same"), "same\n")

        self.sftp("chmod 600 some/part", "rename some/part some/whole", "rm some/link", "rm some/twin", "mkdir some/more")
        self.assertRegex(self.command("ls -l /home/bob/some"),
                         r"^-rwxr-x--x .* a file\ndrwxr-xr-x .* more\n-rw------- .* whole\n$")
        # the user can do only what the user could at a terminal
        self.assertIn("Permission denied", self.sftp("get /etc/shadow " + self.path("shadow"), fails=True))
        self.assertIn("denied", self.sftp(f"put {there} /etc/there", fails=True))
        self.assertIn("not found", self.sftp("get nothing " + self.path("nothing"), fails=True))
        self.sftp("rmdir some", fails=True)

    def test_scp_and_trees(self):
        tree = self.path("source")
        os.makedirs(os.path.join(tree, "sub", "empty"))
        # a directory of more names than one answer holds
        for i in range(60):
            self.make(f"source/sub/a rather long name for a file, so that they take more room {i}", b"%d\n" % i)
        large = self.make("source/large", os.urandom(70000))
        done = self.run_client("scp", "-s", "-r", "-p", *self.options(), tree, "bob@127.0.0.1:copy")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.command("ls /home/bob/copy/sub | wc -l; du -a /home/bob/copy | wc -l").split(), ["61", "64"])
        done = self.run_client("scp", "-s", "-r", *self.options(), "bob@127.0.0.1:copy", self.path("back"))
        self.assertEqual(done.returncode, 0, done.stderr)
        subprocess.run(["diff", "-r", tree, self.path("back")], check=True)
        # without -p the times and modes are those of a new file
        os.chmod(large, 0o644)
        done = self.run_client("scp", "-s", *self.options(), large, "bob@127.0.0.1:/tmp/")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertRegex(self.command("ls -l /tmp/large"), r"^-rw-r--r-- .* bob +bob +70000 ")
        # nothing is left of the servers when the clients have gone, and they take little while they are here
        time.sleep(1)
        self.assertNotIn("sftp-server", self.command("ps"))
        self.speak()
        server = re.search(r"(?m)^bob( +\S+){5} +(\d+) .* sftp-server$", self.command("ps"))
        self.assertTrue(server and int(server.group(2)) <= (100 if BOARD.memory > 1024 else 20), server)
        self.assertNotRegex(self.command("ps"), r"(?m)^bob .* -?sh$")

    def test_the_older_scp(self):
        """What scp does with -O, and did before OpenSSH 9: it runs the scp of the other machine."""
        os.makedirs(self.path("source/a/b"))
        data = os.urandom(300001)
        self.make("source/a/b/large", data)
        os.chmod(self.make("source/small", b"small\n"), 0o604)
        scp = ("scp", "-O", "-r", "-p", *self.options())
        done = self.run_client(*scp, self.path("source"), "bob@127.0.0.1:copy")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertRegex(self.command("cd /home/bob/copy; ls -l small; wc -c < a/b/large"),
                         r"^-rw----r-- +1 bob +bob +6 .* small\n300001\n$")
        done = self.run_client(*scp, "bob@127.0.0.1:copy", self.path("back"))
        self.assertEqual(done.returncode, 0, done.stderr)
        subprocess.run(["diff", "-r", self.path("source"), self.path("back")], check=True)
        self.assertIn(b"Permission denied", self.run_client(*scp, self.path("source/small"), "bob@127.0.0.1:/etc").stderr)

    def test_the_protocol(self):
        client = self.speak()
        self.assertEqual(client.ask(REALPATH, text(""))[1][4:], text("/home/bob") * 2 + u32(0))
        for path, whole in (("new", "/home/bob/new"), ("/etc/../tmp/./x", "/tmp/x"), ("/x", "/x"), ("/", "/")):
            with self.subTest(path=path):
                self.assertEqual(client.ask(REALPATH, text(path))[1][4:], text(whole) * 2 + u32(0))
        self.assertEqual(client.ask(REALPATH, text("no/new")), (STATUS, NO_SUCH_FILE))
        self.assertEqual(client.ask(REALPATH, text("/etc/passwd/x")), (STATUS, NO_SUCH_FILE))

        # a file is written where the client says, in any order
        handle = client.open("file", 2 | 8 | 32)
        write = lambda at, data: client.ask(WRITE, handle, struct.pack(">Q", at), text(data))
        self.assertEqual(write(5, b"world"), (STATUS, OK))
        self.assertEqual(write(0, b"hello"), (STATUS, OK))
        # more than the server said it would take at once, but no more than is allowed
        self.assertEqual(write(10, bytes(100000)), (STATUS, OK))
        self.assertEqual(client.ask(EXTENDED, text("fsync@openssh.com"), handle), (STATUS, OK))
        self.assertEqual(client.ask(READ, handle, struct.pack(">QI", 0, 5)), (STATUS, FAILURE))
        self.assertEqual(client.ask(CLOSE, handle), (STATUS, OK))
        self.assertEqual(client.ask(CLOSE, handle), (STATUS, FAILURE))
        self.assertEqual(client.ask(FSTAT, text("something else")), (STATUS, FAILURE))
        self.assertEqual(client.ask(OPEN, text("file"), u32(2 | 8 | 32, 0)), (STATUS, FAILURE))
        attributes = client.ask(STAT, text("file"))[1]
        self.assertEqual(struct.unpack(">IQIII", attributes[:24]), (15, 100010, 1000, 1000, 0o100644))
        handle = client.open("file", 1)
        self.assertEqual(client.ask(READ, handle, struct.pack(">QI", 3, 4)), (DATA, text("lowo")))
        self.assertEqual(client.ask(READ, handle, struct.pack(">QI", 100010, 4)), (STATUS, END))
        kind, body = client.ask(READ, handle, struct.pack(">QI", 0, 1 << 30))
        self.assertEqual((kind, body[4:14]), (DATA, b"helloworld"))
        self.assertEqual(client.ask(CLOSE, handle), (STATUS, OK))
        self.assertEqual(client.ask(SETSTAT, text("file"), struct.pack(">IQII", 5, 7, 0o600, 0)[:16]), (STATUS, OK))
        self.assertEqual(client.ask(LSTAT, text("file"))[1][:24], struct.pack(">IQIII", 15, 7, 1000, 1000, 0o100600))
        handle = client.open("file", 2 | 4)
        self.assertEqual(client.ask(WRITE, handle, struct.pack(">Q", 0), text("!")), (STATUS, OK))
        client.ask(CLOSE, handle)
        self.assertEqual(self.command("cat /home/bob/file; echo"), "hellowo!\n")

        # RENAME leaves what is there alone; OpenSSH's addition does not
        self.assertEqual(client.ask(SYMLINK, text("file"), text("link")), (STATUS, OK))
        self.assertEqual(client.ask(READLINK, text("link"))[1], u32(1) + text("file") * 2 + u32(0))
        self.assertEqual(client.ask(RENAME, text("file"), text("link")), (STATUS, FAILURE))
        self.assertEqual(client.ask(EXTENDED, text("posix-rename@openssh.com"), text("file"), text("link")), (STATUS, OK))
        self.assertEqual(client.ask(LSTAT, text("file")), (STATUS, NO_SUCH_FILE))

        # no more files are open at once than there is room for, and they can be closed again
        handles = [client.open("link", 1) for _ in range(16)]
        self.assertEqual(client.ask(OPEN, text("link"), u32(1, 0)), (STATUS, FAILURE))
        self.assertEqual([client.ask(CLOSE, h) for h in handles], [(STATUS, OK)] * 16)
        handle = client.open("/", 0, kind=OPENDIR)
        self.assertEqual(client.ask(READ, handle, struct.pack(">QI", 0, 4)), (STATUS, FAILURE))
        names = 0
        while (answer := client.ask(READDIR, handle))[0] == NAME:
            names += struct.unpack(">I", answer[1][:4])[0]
        self.assertEqual(answer, (STATUS, END))
        self.assertEqual(names, int(self.command("ls -a / | wc -l")))

        # what makes no sense is answered, and does not stop what comes after it
        for request in ((99, b""), (STAT, b""), (STAT, u32(1000) + b"short"), (STAT, text(b"a\0b")), (OPEN, text("link")),
                        (MKDIR, text("made"), u32(4)), (RENAME, text("link")), (EXTENDED, text("made@up")),
                        (EXTENDED, u32(0xFFFFFFFF)), (WRITE, handle, struct.pack(">QI", 0, 50), b"less"),
                        (STAT, text("x" * 20000))):
            with self.subTest(request=request):
                self.assertIn(client.ask(*request), ((STATUS, BAD_MESSAGE), (STATUS, UNSUPPORTED)))
        self.assertEqual(client.ask(STAT, text("made")), (STATUS, NO_SUCH_FILE))
        self.assertEqual(client.ask(STAT, text("link"))[0], ATTRS)
        # but one longer than any is not SFTP at all
        client.process.stdin.write(b"\xff" * 5)
        client.process.stdin.flush()
        self.assertEqual(client.process.wait(timeout=20), 1)


if __name__ == "__main__":
    unittest.main()
