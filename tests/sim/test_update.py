"""Bringing a card up to date on a running system, with the archive that ./build.sh card makes."""

import os
import re
import shutil
import subprocess
import tarfile
import unittest

import cards
from board import BOARD, BUILD
from test_storage import CardCase

ARCHIVE = os.path.join(BUILD, BOARD.image.replace(".uf2", "-update.tar"))
FIRMWARE = "/mnt/fat/pico2-apps/" + BOARD.image


@unittest.skipUnless(os.path.exists(ARCHIVE), "there is no archive; run ./build.sh card")
@unittest.skipUnless(cards.have_dosfstools(), "mkfs.fat is not installed")
class UpdateTest(CardCase):
    def test_archive(self):
        with tarfile.open(ARCHIVE) as archive:
            members = archive.getmembers()
        self.assertEqual({(m.uid, m.gid) for m in members}, {(0, 0)})
        self.assertEqual({oct(m.mode) for m in members if m.isreg()}, {"0o644", "0o755"})
        self.assertEqual([m.name for m in members if m.isdir()], [])
        # what the user has changed there must not be put back
        self.assertEqual([m.name for m in members if not re.match("mnt/(fat/pico2-apps|sd/usr)/", m.name)], [])

    def test_unpacking(self):
        # room for the archive, what is in it and the journal
        self.first, self.second = cards.partitioned(self.image, 96)
        cards.fat(self.image, self.first)
        tree = os.path.join(self.dir, "tree")
        for name, text in (("usr/bin/ed", "an old one\n"), ("usr/bin/mine", "the user's\n"), ("home/note", "kept\n")):
            os.makedirs(os.path.dirname(os.path.join(tree, name)), exist_ok=True)
            with open(os.path.join(tree, name), "w") as f:
                f.write(text)
        os.makedirs(os.path.join(tree, "var"))
        shutil.copy(ARCHIVE, os.path.join(tree, "home", "update.tar"))
        cards.ext2(self.image, self.second, tree, kind="ext4")
        self.start(self.image)
        self.command("mkdir /mnt/fat/pico2-apps; echo old > " + FIRMWARE)
        self.assertEqual(self.command("tar -C / -xf /home/update.tar; echo $?", timeout=240), "0\n")
        self.assertEqual(self.command("cat /usr/bin/mine /home/note"), "the user's\nkept\n")
        self.assertRegex(self.command("ls -l /usr/bin/ed /usr/bin/mine"), r"^-rwxr-xr-x .* root +root .*\n-rw-rw-r-- .*\n$")
        self.assertEqual(self.command("printf 'a\\nhello\\n.\\np\\nQ\\n' | ed"), "hello\n")
        with tarfile.open(ARCHIVE) as archive:
            new = archive.extractfile(FIRMWARE[1:]).read()
        done = subprocess.run(["cksum"], input=new, capture_output=True, check=True)
        self.assertEqual(self.command("cksum < " + FIRMWARE).split(), done.stdout.decode().split())
        # an archive with its directories in it, as tar makes one of build/card, does no harm either
        self.command("mkdir -p /tmp/new/mnt/sd/home /tmp/new/mnt/sd/usr/share; echo more > /tmp/new/mnt/sd/usr/share/more; "
                     "tar -C /tmp/new -cf /tmp/new.tar mnt")
        self.assertEqual(self.command("tar -C / -xf /tmp/new.tar 2>&1; echo $?"), "0\n")
        self.assertEqual(self.command("cat /home/note /usr/share/more"), "kept\nmore\n")
        self.assertEqual(self.command("umount /mnt/fat; sync"), "")
        self.sim.close()
        self.assertEqual(cards.check_ext2(self.image, self.second)[0] & 4, 0)
        self.assertEqual(cards.check_fat(self.image, self.first)[0], 0)


if __name__ == "__main__":
    unittest.main()
