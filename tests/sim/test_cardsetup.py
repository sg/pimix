"""What a start does about a card's /etc and /root, and cardsetup, which sees to them."""

import os
import re
import shutil
import subprocess
import sys
import unittest

import cards
from board import BUILD
from simulator import REPO, UF2, Simulator
from test_storage import PROMPT, STAGE, CardCase

QUESTION = r"Keep them on the card\? \[Y/n\] $"
NOTHING = "ls: lstat /mnt/sd/.pimix: No such file or directory\n"


class CardSetupCase(CardCase):
    def setUp(self):
        super().setUp()
        self.tree = os.path.join(self.dir, "tree")
        os.makedirs(self.tree)

    def put(self, name, text):
        path = os.path.join(self.tree, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)

    def put_etc(self):
        shutil.copytree(os.path.join(STAGE, "etc"), os.path.join(self.tree, "etc"))

    def make(self, marked=False):
        cards.ext2(self.image, self.second, self.tree, marked=marked, kind="ext4")

    def until_asked(self, keyboard=False):
        self.sim = Simulator(UF2, card=self.image, terminal=True, keyboard=keyboard, args=("--fast",))
        self.addCleanup(self.sim.close)
        return self.sim.expect("(?s)(.*)" + QUESTION, timeout=30).group(1)

    def until_prompt(self, timeout=40):
        return self.sim.expect(r"(?ms)(.*)" + PROMPT, timeout=timeout).group(1)

    def restart(self):
        """Starts again with the card as it was left, and returns what was shown."""
        self.command("sync")
        self.sim.close()
        return self.start(self.image)

    def mark(self):
        return self.command("cat /mnt/sd/.pimix")

    def mounted(self):
        return re.findall(r"/mnt/sd/(etc|root) on /\1 ", self.command("mount"))


class CardSetupTest(CardSetupCase):
    def test_yes(self):
        self.put("usr/lib/tcc/note", "a card from before cards were marked\n")
        self.make()
        said = self.until_asked()
        self.assertIn("/etc   will be copied to it\n", said)
        self.assertIn("/root  will be copied to it\n", said)
        self.sim.send("y")
        self.assertTrue(self.until_prompt().startswith("yes\n"))
        self.assertEqual(sorted(self.mounted()), ["etc", "root"])
        self.assertRegex(self.mark(), r"^format=1\nversion=\S+\netc=card\nroot=card\n$")
        self.assertIn(f"version={self.command('uname -r')}", self.mark())
        # only root reads the passwords, there and in the record of what was shipped
        self.assertRegex(self.command("ls -l /mnt/sd/etc/shadow /mnt/sd/var/lib/pimix/etc/shadow"),
                         r"^-rw------- .* root .*\n-rw------- .* root .*\n$")
        self.assertRegex(self.command("ls -ld /mnt/sd/root"), r"^drwx------ ")
        self.command("echo pocket > /etc/hostname; echo kept > /root/note")
        said = self.restart()
        self.assertNotIn("Keep them", said)
        self.assertNotIn("cardsetup:", said)
        self.assertEqual(self.command("hostname; cat /root/note"), "pocket\nkept\n")
        self.sim.close()
        self.assertEqual(cards.check_ext2(self.image, self.second)[0] & 4, 0)

    def test_no(self):
        self.put_etc()
        self.put("etc/hostname", "pocket\n")
        self.make()
        said = self.until_asked()
        self.assertIn("/etc   is there already\n", said)
        self.assertIn("/root  will be copied to it\n", said)
        self.sim.send("n")
        self.assertIn('"cardsetup" does it at any time', self.until_prompt())
        self.assertEqual(self.mounted(), [])
        self.assertEqual(self.command("hostname"), "pimix\n")
        self.assertNotIn("Keep them", self.restart())
        self.assertEqual(self.mounted(), [])
        self.assertIn("mount: /mnt/sd/etc: the card is not set up for it; see cardsetup\n",
                      self.command("mount /etc 2>&1"))
        # by hand it needs no question
        self.assertEqual(self.command("cardsetup"),
                         "The card has /etc and /root now, and they are used from the next start on.\n")
        self.assertEqual(self.command("cardsetup"),
                         "The card has /etc and /root now, and they are used from the next start on.\n")
        self.restart()
        self.assertEqual(sorted(self.mounted()), ["etc", "root"])
        self.assertEqual(self.command("hostname"), "pocket\n")
        self.assertEqual(self.command("cardsetup"), "The card keeps /etc and /root.\n")

    def test_no_answer(self):
        self.put_etc()
        self.put("etc/hostname", "pocket\n")
        self.make()
        self.until_asked()
        said = self.until_prompt(timeout=60)
        self.assertTrue(said.startswith("(no answer)\nIt is asked again at the next start.\n"))
        # an /etc that was used before it was asked about still is
        self.assertEqual(self.mounted(), ["etc"])
        self.assertEqual(self.command("hostname"), "pocket\n")
        self.assertEqual(self.command("ls /mnt/sd/.pimix 2>&1"), NOTHING)
        self.command("sync")
        self.sim.close()
        self.until_asked()

    def test_answer_on_the_keyboard(self):
        self.put("usr/lib/tcc/note", "\n")
        self.make()
        self.until_asked(keyboard=True)
        self.sim.expect_screen(r"Keep them on the card\? \[Y/n\]")
        # no line of it is broken in two
        self.assertIn("Otherwise accounts, settings and root's files are\nlost at power off.\n",
                      self.sim.screen().text)
        self.sim.type("y")
        self.assertTrue(self.until_prompt().startswith("yes\n"))
        self.assertEqual(sorted(self.mounted()), ["etc", "root"])

    def test_a_card_from_elsewhere(self):
        self.put("etc/hostname", "elsewhere\n")
        self.put("root/note", "not ours\n")
        self.make()
        self.assertNotIn("Keep them", self.start(self.image))
        self.assertEqual(self.mounted(), [])
        self.assertEqual(self.command("hostname; ls /mnt/sd/.pimix 2>&1"), "pimix\n" + NOTHING)

    def test_a_card_of_a_newer_pimix(self):
        self.put_etc()
        self.put(".pimix", "format=2\netc=card\nroot=firmware\n")
        self.make()
        self.assertIn("cardsetup: a newer Pimix has set this card up", self.start(self.image))
        self.assertEqual(self.mounted(), ["etc"])
        self.assertEqual(self.mark(), "format=2\netc=card\nroot=firmware\n")


class NewFirmwareTest(CardSetupCase):
    def test_what_it_changes(self):
        self.put_etc()
        cards.set_up(self.tree)
        shipped = "var/lib/pimix/etc/"
        new = open(os.path.join(STAGE, "etc", "rc.network")).read()
        # as if the firmware that the card was last used with had other files
        self.put(shipped + "profile", "# old\n")
        self.put("etc/profile", "# old\n")
        self.put(shipped + "rc.network", "# old\n")
        self.put("etc/rc.network", "# old, and changed by the user\n")
        self.put(shipped + "motd", "Hello.\n")
        os.remove(os.path.join(self.tree, "etc", "motd"))
        os.remove(os.path.join(self.tree, shipped, "group"))
        os.remove(os.path.join(self.tree, "etc", "group"))
        self.put("etc/passwd", open(os.path.join(STAGE, "etc", "passwd")).read() + "sam:x:1000:1000:Sam:/home/sam:/bin/sh\n")
        self.put("etc/mine", "the user's own\n")
        self.make()
        said = self.start(self.image)
        self.assertEqual(sorted(re.findall("cardsetup: (.*)\n", said)), [
            "/etc/profile is updated",
            "/etc/rc.network is not from the current Pimix firmware. The current version will be saved as /etc/rc.network.new"])
        self.assertEqual(self.command("cat /etc/rc.network /etc/mine; tail -n 1 /etc/passwd; ls /etc/motd 2>&1"),
                         "# old, and changed by the user\nthe user's own\nsam:x:1000:1000:Sam:/home/sam:/bin/sh\n"
                         "ls: lstat /etc/motd: No such file or directory\n")
        self.assertEqual(self.command("ls /etc/*.new; ls /etc/group"), "/etc/rc.network.new\n/etc/group\n")
        # it is said once
        self.assertNotIn("cardsetup:", self.restart())
        self.sim.close()
        self.assertEqual(cards.ext2_file(self.image, self.second, "/etc/rc.network.new").decode(), new)
        with open(os.path.join(STAGE, "etc", "profile"), "rb") as f:
            self.assertEqual(cards.ext2_file(self.image, self.second, "/etc/profile"), f.read())

    def test_a_card_with_no_record(self):
        # as the cards are whose /etc was copied by hand
        self.put_etc()
        self.put("etc/rc.network", "# the user's\n")
        self.put("etc/shadow", "root::20000::::::\n")
        self.put(".pimix", "format=1\netc=card\nroot=firmware\n")
        self.make()
        said = self.start(self.image)
        self.assertEqual(re.findall("cardsetup: (.*)\n", said),
                         ["/etc/rc.network is not from the current Pimix firmware. The current version will be saved as /etc/rc.network.new"])
        self.assertEqual(self.command("cat /etc/shadow; ls /etc/*.new"), "root::20000::::::\n/etc/rc.network.new\n")


@unittest.skipUnless(cards.have_dosfstools(), "mkfs.fat is not installed")
class MkcardTest(CardSetupCase):
    def test_a_card_that_is_ready(self):
        card = os.path.join(self.dir, "card")
        self.tree = os.path.join(card, "mnt", "sd")
        self.put("home/note", "\n")
        self.put("../fat/pico2-apps/a long name.uf2", "firmware\n" * 1000)
        self.put("../fat/SHORT.TXT", "short\n")
        subprocess.run([sys.executable, os.path.join(REPO, "tools", "mkcard"), "-s", "64", "-f", "40",
                        "--system", os.path.join(BUILD, "user", "stage"), self.image, card],
                       check=True, stdout=subprocess.DEVNULL)
        self.assertFalse(os.path.exists(os.path.join(self.tree, "etc")))
        said = self.start(self.image)
        self.assertNotIn("Keep them", said)
        self.assertNotIn("cardsetup:", said)
        self.assertEqual(sorted(self.mounted()), ["etc", "root"])
        self.assertIn("/dev/sd0p2 on /mnt/sd type ext4 (rw)\n", self.command("mount"))
        self.assertEqual(self.command("cd /mnt/fat; ls; ls pico2-apps; cat SHORT.TXT; wc -c < 'pico2-apps/a long name.uf2'; cd").split(),
                         "SHORT.TXT pico2-apps a long name.uf2 short 9000".split())
        self.assertRegex(self.mark(), r"^format=1\nversion=\S+\ncreated=\d{4}-\d\d-\d\d\netc=card\nroot=card\n$")
        self.assertRegex(self.command("ls -l /etc/shadow; ls -ld /mnt/sd/root"), r"^-rw------- .*\ndrwx------ .*\n$")


if __name__ == "__main__":
    unittest.main()
