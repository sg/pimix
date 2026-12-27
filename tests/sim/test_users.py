"""Users: accounts and passwords, what the kernel lets each user do, and the programs that
change who a process is."""

import hashlib
import os
import re
import shutil
import tempfile
import unittest

from cards import ext2, partitioned, with_programs
from board import BUILD
from simulator import UF2, Simulator

STAGE = os.path.join(BUILD, "user", "stage")
# to be searched for with (?m); root's prompt ends in # and anyone else's in $
PROMPT = r"^/\S* [#$] $"
PASSWORD = "wonder7"


class UserCase(unittest.TestCase):
    def setUp(self):
        self.start()

    def start(self, card=None):
        self.sim = Simulator(UF2, card=card, terminal=True, args=("--fast",))
        self.addCleanup(self.sim.close)

    def ready(self):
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

    def answer(self, question, text, timeout=30):
        self.sim.expect(question + r"$", timeout=timeout)
        self.sim.send(text + "\r")

    def add(self, name, *groups, password=PASSWORD):
        self.sim.send(" ".join(("adduser", name) + groups) + "\r")
        self.answer("New password: ", password)
        self.answer("Again: ", password)
        self.sim.expect(rf"(?m)^the password of {name} is changed\n" + PROMPT, timeout=30)

    def become(self, name):
        """As root, which is asked for no password."""
        self.sim.send(f"su - {name}\r")
        self.sim.expect(rf"(?m)^/home/{name} \$ $", timeout=20)

    def leave(self):
        self.sim.send("exit\r")
        self.sim.expect("(?m)" + PROMPT, timeout=20)


class AccountTest(UserCase):
    def test_what_the_system_starts_with(self):
        self.ready()
        self.assertEqual(self.command("id; id -u; id -un; whoami"), "uid=0(root) gid=0(root) groups=0(root)\n0\nroot\nroot\n")
        # the passwords are root's alone to read, and two programs act as root for whoever runs them
        listing = self.command("ls -l /etc/shadow /bin/su /bin/passwd /bin/login; ls -ld /root /tmp")
        for line in (r"-rw------- +1 root +root .* /etc/shadow", r"-rwsr-xr-x +1 root +root .* /bin/su",
                     r"-rwsr-xr-x +1 root +root .* /bin/passwd", r"-rwxr-xr-x +1 root +root .* /bin/login",
                     r"drwx------ .* /root", r"drwxrwxrwt .* /tmp"):
            self.assertRegex(listing, line)
        # hardware that could be used to spy or to play tricks is for root and one group
        devices = self.command("ls -l /dev/kbd /dev/fb0 /dev/gpio/4 /dev/audio /dev/sd0 /dev/wlan0 /dev/null /dev/console")
        for line in (r"cr--r----- +1 root +hw .* /dev/kbd", r"crw-rw---- +1 root +hw .* /dev/fb0", r"crw-rw---- +1 root +hw .* /dev/gpio/4",
                     r"crw-rw---- +1 root +hw .* /dev/audio", r"crw-r--r-- +1 root +root .* /dev/wlan0",
                     r"crw-rw-rw- +1 root +root .* /dev/null", r"crw------- +1 root +root .* /dev/console"):
            self.assertRegex(devices, line)

    def test_making_an_account(self):
        self.ready()
        self.add("ann", "hw")
        made = self.command("grep ann /etc/passwd /etc/group /etc/shadow; ls -ld /home/ann")
        self.assertIn("/etc/passwd:ann:x:1000:1000::/home/ann:/bin/sh\n", made)
        self.assertIn("/etc/group:hw:x:20:ann\n/etc/group:ann:x:1000:\n", made)
        self.assertRegex(made, r"(?m)^drwxr-xr-x +2 ann +ann .* /home/ann$")
        # what is kept of the password is what PBKDF2 makes of it, and not the password
        kept = re.search(r"shadow:ann:\$pbkdf2-sha256\$(\d+)\$([./0-9A-Za-z]{16})\$([0-9a-f]{64})\n", made)
        self.assertTrue(kept, made)
        self.assertEqual(hashlib.pbkdf2_hmac("sha256", PASSWORD.encode(), kept.group(2).encode(), int(kept.group(1))).hex(),
                         kept.group(3))
        self.assertNotIn(PASSWORD, made)

        self.add("bob")
        self.assertIn("/etc/passwd:bob:x:1001:1001::/home/bob:/bin/sh\n", self.command("grep bob /etc/passwd /etc/group"))
        # a number a group has is not given to a new user, whose group would have it too
        self.assertEqual(self.command("echo staff:x:1005: >> /etc/group"), "")
        self.add("eve")
        self.assertEqual(self.command("grep eve /etc/passwd"), "eve:x:1006:1006::/home/eve:/bin/sh\n")
        # an account that could not be finished is taken out again, so adduser can be run again
        self.assertEqual(self.command("touch /etc/shadow.new; adduser carol hw; echo $?; grep -c carol /etc/passwd /etc/group"),
                         "adduser: /etc/shadow.new is there: another program is changing the file, or one was cut short\n"
                         "1\n/etc/passwd:0\n/etc/group:0\n")
        self.assertEqual(self.command("rm /etc/shadow.new; grep ^hw: /etc/group"), "hw:x:20:ann\n")
        self.assertEqual(self.command("adduser ann"), "adduser: there is already a user or a group called ann\n")
        self.assertEqual(self.command("adduser Ann; adduser carol wheel"),
                         "adduser: a name starts with a small letter and has at most 16 characters\n"
                         "adduser: there is no group wheel\n")
        self.become("ann")
        self.assertEqual(self.command("id; echo $HOME $USER $LOGNAME $SHELL"),
                         "uid=1000(ann) gid=1000(ann) groups=1000(ann),20(hw)\n/home/ann ann ann /bin/sh\n")
        self.assertEqual(self.command("adduser dave"), "adduser: only root makes accounts\n")
        self.assertRegex(self.command("ps | grep ' sh$' | tail -n 1"), r"^ann +\d+ ")

    def test_passwords(self):
        self.ready()
        self.add("ann")
        self.become("ann")
        # su asks for the password of the user to become, and waits before saying it was wrong
        self.sim.send("su ann\r")
        self.answer("Password: ", "not-it")
        self.sim.expect(r"(?m)^su: that is not the password of ann\n" + PROMPT, timeout=30)
        self.assertEqual(self.command("su; echo $?"), "su: root has no password, so nobody else can become root\n1\n")
        self.assertEqual(self.command("passwd root"), "passwd: only root changes the password of another user\n")

        # a user changes their own, after giving the one they have
        self.sim.send("passwd\r")
        self.answer("Current password: ", "not-it")
        self.sim.expect(r"(?m)^passwd: that is not the password\n" + PROMPT, timeout=30)
        self.sim.send("passwd\r")
        self.answer("Current password: ", PASSWORD)
        self.answer("New password: ", "better8")
        self.answer("Again: ", "better9")
        self.sim.expect(r"(?m)^passwd: the two are not the same; nothing is changed\n" + PROMPT, timeout=30)
        self.sim.send("passwd\r")
        self.answer("Current password: ", PASSWORD)
        self.answer("New password: ", "better8")
        self.answer("Again: ", "better8")
        self.sim.expect(r"(?m)^the password of ann is changed\n" + PROMPT, timeout=30)
        self.sim.send("su ann\r")
        self.answer("Password: ", "better8")
        self.sim.expect(r"(?m)^\$ $", timeout=30)
        self.sim.send("exit\r")
        self.sim.expect("(?m)" + PROMPT, timeout=20)
        self.leave()

        # root locks an account and takes a password away
        self.assertEqual(self.command("passwd -l ann; grep ann /etc/shadow"), "ann is locked\nann:*\n")
        self.sim.send("login ann\r")
        self.answer("Password: ", "better8")
        self.sim.expect(r"Login incorrect\n\npimix login: $", timeout=30)
        self.sim.send("\x03")
        self.sim.expect("(?m)" + PROMPT, timeout=20)
        self.assertEqual(self.command("passwd -d ann; grep ann /etc/shadow"), "ann has no password now\nann:\n")
        # nothing was left beside the file by all that rewriting
        self.assertEqual(self.command("ls /etc | grep -c new"), "0\n")

    def test_login(self):
        self.ready()
        self.add("ann")
        # the name on the command line, then the one question
        self.sim.send("login ann\r")
        self.answer("Password: ", PASSWORD)
        self.sim.expect(r"(?m)^Welcome to Pimix\.\n/home/ann \$ $", timeout=30)
        self.assertEqual(self.command("id -un; tty; ls -l $(tty) | cut -c1-10; echo $TERM $HOME"),
                         "ann\n/dev/ttyS0\ncrw-------\nvt100 /home/ann\n")
        self.assertEqual(self.command("login ann"), "login: only root can start a session; su changes user\n")
        self.leave()
        # a name that does not exist is asked for a password like one that does
        self.sim.send("login\r")
        self.answer("pimix login: ", "zed")
        self.answer("Password: ", "anything")
        self.sim.expect(r"Login incorrect\n\npimix login: $", timeout=30)
        # root has no password, and at a terminal of the machine itself gets in without one
        self.sim.send("root\r")
        self.sim.expect(r"(?m)^Welcome to Pimix\.\n/root # $", timeout=30)
        self.leave()

    def test_a_terminal_that_asks(self):
        # the card has an /etc of its own, in which the serial port is told to ask
        directory = tempfile.mkdtemp(prefix="pimix-users-")
        self.addCleanup(shutil.rmtree, directory, ignore_errors=True)
        tree = os.path.join(directory, "files")
        shutil.copytree(os.path.join(STAGE, "etc"), os.path.join(tree, "etc"))
        with open(os.path.join(tree, "etc", "ttys"), "w") as f:
            f.write("ttyS0 vt100 login\n")
        image = os.path.join(directory, "card.img")
        _, second = partitioned(image)
        ext2(image, second, tree)
        self.sim.close()
        self.start(card=image)
        self.sim.expect(r"pimix login: $", timeout=30)
        self.sim.send("root\r")
        self.sim.expect(r"(?m)^Welcome to Pimix\.\n/root # $", timeout=30)
        self.assertEqual(self.command("id -un; tty"), "root\n/dev/ttyS0\n")
        # when the shell ends the terminal asks again
        self.sim.send("exit\r")
        self.sim.expect(r"pimix login: $", timeout=30)


class PermissionTest(UserCase):
    def setUp(self):
        directory = tempfile.mkdtemp(prefix="pimix-users-")
        self.addCleanup(shutil.rmtree, directory, ignore_errors=True)
        self.start(card=with_programs(directory))
        self.ready()
        self.add("ann", "hw")
        self.add("bob")

    def test_files(self):
        self.assertEqual(self.command("echo secret > /tmp/roots; chmod 600 /tmp/roots; echo open > /tmp/open; mkdir /tmp/shut; "
                                      "chmod 700 /tmp/shut; echo inside > /tmp/shut/file"), "")
        self.become("ann")
        self.assertEqual(self.command("cat /etc/shadow"), "cat: open /etc/shadow: Permission denied\n")
        self.assertEqual(self.command("cat /tmp/roots; cat /tmp/open; cat /tmp/shut/file"),
                         "cat: open /tmp/roots: Permission denied\nopen\ncat: open /tmp/shut/file: Permission denied\n")
        self.assertEqual(self.command("echo x > /tmp/open; echo x > /etc/new; mkdir /etc/dir"),
                         "-sh: /tmp/open: Permission denied\n-sh: /etc/new: Permission denied\nmkdir: mkdir /etc/dir: Permission denied\n")
        self.assertEqual(self.command("rm -f /etc/passwd /tmp/open; ls /etc/passwd /tmp/open; ls /root"),
                         "/etc/passwd\n/tmp/open\nls: opendir /root: Permission denied\n")
        self.assertEqual(self.command("rm /tmp/open < /dev/null 2>&1 | tail -n 1; unlink /etc/passwd"),
                         "rm: cannot remove '/tmp/open': Not owner\nunlink: unlink: '/etc/passwd': Permission denied\n")
        # what a user makes is theirs, and theirs to close to others
        self.assertRegex(self.command("echo mine > note; mkdir d; ln -s note link; ls -ld d note; ls -l link | cut -c1-30"),
                         r"^drwxr-xr-x +2 ann +ann .* d\n-rw-r--r-- +1 ann +ann .* note\nlrwxrwxrwx +1 ann +ann")
        # a file cannot be given away, but can be moved to another group its owner is in
        self.assertRegex(self.command("chmod 600 note; chown bob note; chown root:root note; chgrp hw note; ls -l note"),
                         r"^chown: chown note: Not owner\nchown: chown note: Not owner\n-rw------- +1 ann +hw +5 .* note\n$")
        self.assertEqual(self.command("echo anns > /tmp/anns; chmod 666 /tmp/anns; touch /tmp/open"),
                         "touch: utimensat /tmp/open: Permission denied\n")
        self.leave()
        self.become("bob")
        self.assertEqual(self.command("cat /home/ann/note; id -Gn"), "cat: open /home/ann/note: Permission denied\nbob\n")
        # /tmp is everyone's to make files in, and a file there is its owner's to remove
        self.assertEqual(self.command("echo bobs >> /tmp/anns; cat /tmp/anns; rm -f /tmp/anns; mv /tmp/anns /tmp/taken"),
                         "anns\nbobs\nmv: /tmp/anns -> /tmp/taken: Not owner\n")
        self.leave()
        self.assertEqual(self.command("cat /home/ann/note /tmp/shut/file; rm -r /home/ann/note /tmp/shut /tmp/anns /tmp/roots; echo $?"),
                         "mine\ninside\n0\n")

    def test_what_only_root_may_do(self):
        self.become("bob")
        for command, refusal in (
                ("kill -9 1", "-sh: kill: 1: Not owner\n"),
                ("dmesg -E", "dmesg: /dev/kmsg: Permission denied\n"),
                ("mount -t tmpfs none /mnt/ram", "mount: none on /mnt/ram: Not owner\n"),
                ("umount /dev", "umount: /dev: Not owner\n"),
                ("hostname other", "hostname: sethostname: Not owner\n"),
                ("reboot", "reboot: Not owner\n"),
                ("echo 2000000000 > /dev/rtc", "-sh: /dev/rtc: Permission denied\n"),
                ("mknod /tmp/disk b 8 0", "mknod: mknod /tmp/disk: Not owner\n"),
                ("cat /dev/sd0 /dev/console", "cat: open /dev/sd0: Permission denied\ncat: open /dev/console: Permission denied\n"),
                ("nc -l 80", "nc: port 80: Permission denied\n"),
                ("wifi leave", "wifi: leave: Not owner\n"),
                ("ifconfig wlan0 10.0.0.1", "ifconfig: wlan0: Not owner\n")):
            with self.subTest(command=command):
                self.assertEqual(self.command(command), refusal)
        # looking is allowed, and so is what every user needs
        self.assertEqual(self.command("wifi; hostname; ping -c 1 127.0.0.1 | tail -n 1 | cut -c1-36"),
                         "not joined to a network\npimix\n--- 127.0.0.1: 1 sent, 1 received, t\n")
        self.assertRegex(self.command("nc -l 8080 < /dev/null & sleep 1; kill $!; wait; echo done"), r"done\n$")
        self.leave()
        self.assertEqual(self.command("hostname; echo still here"), "pimix\nstill here\n")

    def test_the_hardware_group(self):
        self.become("bob")
        self.assertEqual(self.command("gpio 4 1; cat /dev/kbd; echo 50 > /dev/backlight; cat /dev/backlight /dev/battery | wc -l"),
                         "gpio: pin 4: Permission denied\ncat: open /dev/kbd: Permission denied\n"
                         "-sh: /dev/backlight: Permission denied\n2\n")
        self.leave()
        self.become("ann")
        self.assertEqual(self.command("id -Gn; gpio 4 1; gpio 4; gpio 4 in"), "ann hw\n1\n")

    def test_signals_between_users(self):
        self.become("ann")
        self.assertRegex(self.command("sleep 300 &"), r"^\[1\] \d+\n$")
        pid = self.command("echo $!").strip()
        self.sim.send("su - bob\r")
        self.answer("Password: ", PASSWORD)
        self.sim.expect(r"(?m)^/home/bob \$ $", timeout=30)
        self.assertEqual(self.command(f"kill {pid}; kill -0 {pid}; echo $?"),
                         f"-sh: kill: {pid}: Not owner\n-sh: kill: {pid}: Not owner\n1\n")
        self.leave()
        # its owner may, and then it is gone
        self.assertRegex(self.command(f"kill -0 {pid}; echo $?; kill {pid}; wait; echo ended"), r"^0\n(?s:.*)ended\n$")
        self.assertEqual(self.command(f"kill -0 {pid} 2>&1 | grep -c 'No such process'"), "1\n")

    def test_set_user_id(self):
        # id as a file of root's with the bit: whoever runs it acts as root while it runs
        self.assertEqual(self.command("cp /bin/id /tmp/rootid; chmod 4755 /tmp/rootid; cp /bin/id /tmp/plainid; "
                                      "printf '#!/bin/sh\\nid -u\\n' > /tmp/script; chmod 4755 /tmp/script"), "")
        self.become("bob")
        self.assertEqual(self.command("/tmp/rootid; /tmp/plainid"),
                         "uid=1001(bob) gid=1001(bob) euid=0(root) groups=1001(bob)\nuid=1001(bob) gid=1001(bob) groups=1001(bob)\n")
        # a script does not get its file's user
        self.assertEqual(self.command("/tmp/script"), "1001\n")
        # a copy is the copier's, and giving a file away is not allowed, so the bit cannot be had for root
        self.assertEqual(self.command("cp /tmp/rootid mine; chmod 4755 mine; ./mine | cut -d' ' -f1,3; chown root mine"),
                         "uid=1001(bob) groups=1001(bob)\nchown: chown mine: Not owner\n")
        self.leave()
        self.assertEqual(self.command("rm /tmp/rootid /tmp/plainid /tmp/script"), "")


if __name__ == "__main__":
    unittest.main()
