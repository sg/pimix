"""The system log: syslogd, and what programs and the kernel have it write to /var/log."""

import ftplib
import os
import re
import shutil
import socket
import tempfile
import time
import unittest
import urllib.error
import urllib.request

import cards
from test_network import ROOT_PASSWORD, NetworkCase, free_port
from test_storage import CardCase

STAMP = r"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d "
# has syslogd write what it holds; what it is sent to is found by its place in the list
WRITE = "kill -HUP $(ps | grep ' syslogd$' | tr -s ' ' | cut -d ' ' -f 2); sleep 1"
LARGEST = 256 * 1024


def card_with(directory, name="var"):
    """Makes card.img in a directory, with an empty /var or another on it."""
    tree, image = os.path.join(directory, "tree"), os.path.join(directory, "card.img")
    os.makedirs(os.path.join(tree, name))
    cards.ext2(image, cards.partitioned(image)[1], tree)
    return image


class LogCase(CardCase):
    def setUp(self):
        super().setUp()
        self.tree = os.path.join(self.dir, "tree")
        os.makedirs(os.path.join(self.tree, "var"))

    def begin(self, marked=True):
        cards.ext2(self.image, self.second, self.tree, marked=marked)
        return self.start(self.image)

    def log(self, name):
        """What has been written to one of the files, without the times."""
        self.command(WRITE)
        text = self.command(f"cat /var/log/{name}")
        lines = text.splitlines()
        for line in lines:
            self.assertRegex(line, "^" + STAMP)
        return [line[20:] for line in lines]


class LogTest(LogCase):
    def test_where_messages_go(self):
        self.begin()
        kernel = self.log("kernel")
        self.assertTrue(kernel[0].startswith("Pimix "), kernel)
        self.assertIn("sd0p1: 40 MB, FAT32", kernel)
        self.command("logger -t one of the first; logger -p daemon.info -t two -i second; echo raw > /dev/log")
        self.command("logger -p auth.info -t three a login")
        self.command("echo from outside > /dev/kmsg")
        messages = self.log("messages")
        self.assertEqual((messages[0], messages[2]), ("one: of the first", "raw"))
        self.assertRegex(messages[1], r"^two\[\d+\]: second$")
        self.assertEqual(len(messages), 3)
        self.assertEqual(self.log("auth"), ["three: a login"])
        self.assertEqual(self.log("kernel")[-1], "from outside")
        self.assertRegex(self.command("ls -l /var/log"),
                         r"(?s)^-rw------- .* auth\n-rw-r--r-- .* kernel\n-rw-r--r-- .* messages\n$")
        # nothing of a message can act on a terminal or pass for another line
        self.command(r"printf '<13>a\033[2Jb\n2026-01-01 00:00:00 c\n' > /tmp/m; cat /tmp/m > /dev/log")
        self.assertEqual(self.log("messages")[-1], "a?[2Jb?2026-01-01 00:00:00 c")
        self.assertEqual(self.command("syslogd 2>&1"), "syslogd: it is running already\n")

    def test_when_they_are_written(self):
        self.begin()
        self.command(WRITE)
        self.command("logger -t slow quiet")
        self.assertIn("No such file", self.command("sleep 5; cat /var/log/messages 2>&1"))
        # an error takes with it what was waiting
        self.command("logger -p user.err -t fast loud")
        self.assertEqual(re.sub("(?m)^" + STAMP, "", self.command("sleep 12; cat /var/log/messages")),
                         "slow: quiet\nfast: loud\n")
        self.command("logger -t slow again")
        self.assertIn("slow: again\n", self.command("sleep 32; cat /var/log/messages", timeout=60))

    def test_what_a_user_can_do(self):
        self.begin()
        self.command("echo 'bob:x:1000:1000::/:/bin/sh' >> /etc/passwd; echo 'bob:x:1000:' >> /etc/group")
        self.sim.send("su bob\r")
        self.sim.expect(r"(?m)^.*\$ $", timeout=30)
        said = []
        for text in ("logger -p auth.info -t login root logged in on tty0", "cat /dev/log", "cat /var/log/auth"):
            self.sim.send(text + "\r")
            said.append(self.sim.expect(r"(?ms)^(.*)\$ $", timeout=30).group(1))
        self.assertIn("open /dev/log: Permission denied", said[1])
        self.assertRegex(said[2], "open /var/log/auth: (Permission denied|No such file)")
        self.sim.send("exit\r")
        self.sim.expect(r"(?m)^/root # $", timeout=30)
        self.assertEqual(self.log("messages"), ["login: root logged in on tty0"])
        self.assertEqual(self.log("auth"), ["su: root became bob on ttyS0"])

    def test_old_ones_are_put_aside(self):
        os.makedirs(os.path.join(self.tree, "var", "log"))
        full = "2026-01-01 00:00:00 x\n" * (LARGEST // 22)
        for name, text in (("messages", full), ("messages.old", "older\n")):
            with open(os.path.join(self.tree, "var", "log", name), "w") as f:
                f.write(text)
        self.begin()
        self.command("logger -t new page")
        self.assertEqual(self.log("messages"), ["new: page"])
        self.assertEqual(self.command("wc -c < /var/log/messages.old").strip(), str(len(full)))

    def test_stopping(self):
        self.begin()
        self.command("logger -t last words")
        self.sim.send("reboot\r")
        self.sim.expect(r"Restarting\.", timeout=20)
        self.sim.expect("Welcome to Pimix", timeout=30)
        self.sim.close()
        text = cards.ext2_file(self.image, self.second, "/var/log/messages").decode()
        self.assertEqual(re.sub("(?m)^" + STAMP, "", text), "last: words\ninit: restarting\n")

    def test_the_card_taken_away(self):
        self.begin()
        self.log("kernel")
        # nothing is held open, so the card can be unmounted while the log goes on
        self.assertEqual(self.command("cd /; umount /var && umount /mnt/sd; echo $?; cd"), "0\n")
        self.command("logger -t while away")
        self.command(WRITE)
        self.assertIn("No such file", self.command("ls /var/log 2>&1"))
        self.assertEqual(self.command("mount /mnt/sd && mount /var; echo $?"), "0\n")
        self.assertEqual(self.log("messages"), ["while: away"])

    def test_a_card_that_is_not_marked(self):
        self.begin(marked=False)
        self.assertEqual(self.command("ps | grep -c ' syslogd$'"), "0\n")
        self.command("logger nobody reads this")
        self.assertIn("No such file", self.command("ls /var/log 2>&1"))

    def test_a_check_that_found_something(self):
        with open(os.path.join(self.tree, "note"), "w") as f:
            f.write("counted wrong\n")
        cards.ext2(self.image, self.second, self.tree)
        # as a loss of power can leave it
        cards.ext2_damage(self.image, self.second, "set_inode_field /note links_count 5", "set_super_value state 0")
        self.start(self.image)
        self.assertIn("fsck.ext2: /dev/sd0p2 was not unmounted cleanly, and has been put right", self.log("messages"))

    @unittest.skipUnless(cards.have_dosfstools(), "mkfs.fat and fsck.fat (dosfstools) are needed")
    def test_a_check_of_the_fat_partition(self):
        """All that it says is kept if it is short, else the beginning and the totals, and what stopped it."""
        cards.fat(self.image, self.first)
        self.begin()
        self.command("cd /mnt/fat; for i in 0 1 2 3 4 5 6 7 8 9 10 11; do echo $i > LOG$i.TXT; done; cd; sync")
        self.sim.close()
        boot = self.start(self.image)
        said = [line[len("fsck.fat: "):] for line in self.log("messages") if line.startswith("fsck.fat: ")]
        self.assertEqual(said[0], "/dev/sd0p1: was not unmounted cleanly; checking it")
        self.assertRegex(said[-1], "^/dev/sd0p1: 12 files, ")
        for line in said:
            self.assertIn(line + "\n", boot)
        self.command("rm /var/log/messages; sync")
        self.sim.close()

        with open(self.image, "r+b") as image:
            image.seek(self.first[0] * cards.SECTOR)
            data = image.read(8 * 1024 * 1024)
            for i in range(12):
                image.seek(self.first[0] * cards.SECTOR + data.index(f"LOG{i}".ljust(8).encode() + b"TXT") + 26)
                image.write(bytes(2))
        boot = self.start(self.image)
        said = [line[len("fsck.fat: "):] for line in self.log("messages") if line.startswith("fsck.fat: ")]
        self.assertEqual(len(said), 12, said)
        self.assertIn("LOG0.TXT has a size but no contents: fixed", said[1])
        self.assertEqual(said[10], "...")
        self.assertRegex(said[11], "problems put right$")
        self.assertIn("LOG11.TXT has a size but no contents: fixed\n", boot)
        self.command("rm /var/log/messages; sync")
        self.sim.close()

        with open(self.image, "r+b") as image:
            image.seek(self.first[0] * cards.SECTOR + 11)
            image.write(b"\xff\xff")
        self.start(self.image)
        said = self.log("messages")
        self.assertIn("fsck.fat: the check of /dev/sd0p1 ended with status 8", said)
        self.assertTrue(any("the boot sector is damaged" in line for line in said), said)
        self.assertFalse([line for line in said if line.startswith("fsck.fat: fsck.fat:")])


class AccountLogTest(LogCase):
    def ask(self, command, *answers):
        self.sim.send(command + "\r")
        for question, text in answers:
            self.sim.expect(question + "$", timeout=30)
            self.sim.send(text + "\r")

    def back(self):
        self.sim.expect(r"(?m)^/root # $", timeout=40)

    def test_logins_and_passwords(self):
        self.begin()
        self.ask("adduser ann", ("New password: ", "sesame"), ("Again: ", "sesame"))
        self.back()
        self.ask("login ann", ("Password: ", "wrong"), ("login: ", "sesame"), ("Password: ", "x"), ("login: ", "ann"),
                 ("Password: ", "sesame"))
        self.sim.expect(r"\$ $", timeout=30)
        self.ask("su", )
        self.sim.expect(r"has no password.*\n.*\$ $", timeout=30)
        self.sim.send("exit\r")
        self.back()
        # what was typed in place of a name is not in it, as it may be a password
        self.assertEqual(self.log("auth"), [
            "adduser: ann is a new user, number 1000",
            "passwd: the password of ann is changed, by root",
            "login: ann refused on ttyS0: wrong password",
            "login: refused on ttyS0: no such user",
            "login: ann logged in on ttyS0",
            "su: ann refused as root on ttyS0: no password is set"])


class ServerLogTest(NetworkCase):
    FORWARD = (21, 22, 23, 80)

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="pimix-log-")
        self.addCleanup(shutil.rmtree, self.dir, ignore_errors=True)
        self.ports = {port: free_port() for port in self.FORWARD}
        self.start(card_with(self.dir))

    log = LogCase.log

    def test_servers(self):
        self.join()
        self.give_root_a_password()
        self.command("telnetd & ftpd & httpd /etc & sleep 2")
        ftp = ftplib.FTP()
        ftp.connect("127.0.0.1", self.ports[21], timeout=30)
        self.addCleanup(ftp.close)
        for name, password in (("root", "wrong"), ("mistyped", "wrong")):
            with self.assertRaises(ftplib.error_perm):
                ftp.login(name, password)
        ftp.login("root", ROOT_PASSWORD)
        ftp.quit()
        with urllib.request.urlopen(f"http://127.0.0.1:{self.ports[80]}/motd", timeout=20) as page:
            page.read()
        with self.assertRaises(urllib.error.HTTPError):
            urllib.request.urlopen(f"http://127.0.0.1:{self.ports[80]}/no%0Aline", timeout=20)
        with socket.create_connection(("127.0.0.1", self.ports[23]), timeout=20) as conn:
            conn.recv(64)
            time.sleep(1)
        messages = self.log("messages")
        for line in ("telnetd: waiting on port 23", "ftpd: waiting on port 21", "httpd: serving /etc on port 80"):
            self.assertIn(line, messages)
        self.assertRegex("\n".join(messages), r"httpd: [\d.]+ 200 GET /motd\nhttpd: [\d.]+ 404 GET /no\?line(\n|$)")
        self.assertRegex("\n".join(self.log("auth")),
                         r"ftpd: root refused from [\d.]+\nftpd: refused from [\d.]+: no such user\n"
                         r"ftpd: root logged in from [\d.]+\ntelnetd: pts/0 is a connection from [\d.]+$")


if __name__ == "__main__":
    unittest.main()
