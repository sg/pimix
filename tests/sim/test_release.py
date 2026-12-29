"""pimix-update, which installs a release, from a server on this machine that answers as GitHub does."""

import hashlib
import http.server
import io
import json
import os
import re
import shutil
import tarfile
import tempfile
import threading
import unittest

import cards
from board import BOARD
from test_network import NetworkCase, cksum

IMAGE = BOARD.image.replace(".uf2", "")
APPS = "/mnt/fat/pico2-apps"


class Releases(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        path, _, query = self.path.partition("?")
        if path != "/latest" and not query:
            self.send_response(302)
            self.send_header("Content-Security-Policy", "x" * 4200)
            self.send_header("Location", f"{path}?{'y' * 900}")
            self.end_headers()
            return
        data = self.server.files.get(path)
        self.send_response(200 if data is not None else 404)
        self.send_header("Content-Length", str(len(data or b"")))
        self.end_headers()
        self.wfile.write(data or b"")


@unittest.skipUnless(cards.have_dosfstools(), "mkfs.fat is not installed")
class ReleaseTest(NetworkCase):
    def setUp(self):
        self.ports = {}
        self.dir = tempfile.mkdtemp(prefix="pimix-release-")
        self.addCleanup(shutil.rmtree, self.dir, ignore_errors=True)
        # laid out as a release's archive is, but small
        self.uf2 = os.urandom(1500000)
        self.usr = {"usr/bin/ed": b"a new one\n", "usr/share/new": b"new\n"}
        packed = io.BytesIO()
        with tarfile.open(fileobj=packed, mode="w", format=tarfile.GNU_FORMAT) as archive:
            for name, data in ((f"{APPS}/{IMAGE}.uf2"[1:], self.uf2), *(("mnt/sd/" + n, d) for n, d in self.usr.items())):
                member = tarfile.TarInfo(name)
                member.size = len(data)
                archive.addfile(member, io.BytesIO(data))
        self.archive = packed.getvalue()
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Releases)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.shutdown)

    def make_card(self, megabytes=80):
        self.image = os.path.join(self.dir, "card.img")
        self.first, self.second = cards.partitioned(self.image, megabytes)
        cards.fat(self.image, self.first)
        tree = os.path.join(self.dir, "tree")
        for name, text in (("usr/bin/ed", "an old one\n"), ("usr/bin/mine", "the user's\n"), ("usr/bin/gone", "no longer\n"),
                           ("home/note", "kept\n"), ("var/lib/pimix/files", "usr/bin/ed\nusr/bin/gone\nusr/../home/note\n")):
            os.makedirs(os.path.dirname(os.path.join(tree, name)), exist_ok=True)
            with open(os.path.join(tree, name), "w") as f:
                f.write(text)
        cards.ext2(self.image, self.second, tree, kind="ext4")

    def release(self, tag, archive=None):
        """Has the server offer a release."""
        archive = archive or self.archive
        sums = "".join(f"{hashlib.sha256(data).hexdigest()}  {name}\n" for name, data in
                       (("other-update.tar", b""), (f"{IMAGE}-update.tar", self.archive), (f"{IMAGE}.uf2", self.uf2)))
        # what is said of a release can have anything in it
        latest = {"url": "x", "tag_name": tag, "name": "Pimix", "body": 'New: "tag_name": "v99.0.0", and more'}
        self.server.files = {"/latest": json.dumps(latest, separators=(",", ":")).encode(),
                             f"/{tag}/sha256sums.txt": sums.encode(), f"/{tag}/{IMAGE}-update.tar": archive}

    def begin(self, megabytes=80):
        self.make_card(megabytes)
        self.start(card=self.image)
        self.join()
        there = f"http://10.0.2.2:{self.server.server_address[1]}"
        self.command(f"export PIMIX_LATEST={there}/latest PIMIX_FILES={there}")
        self.command(f"mkdir -p {APPS}; echo old > {APPS}/{IMAGE}.uf2")

    def install(self):
        self.sim.send("pimix-update\r")
        self.sim.expect(r"install it on the card\? \[y/N\] $", timeout=60)
        self.sim.send("y\r")

    def test_what_is_offered(self):
        self.release("v0.0.1")
        self.begin()
        running = self.command("uname -r").strip()
        if running.startswith("v"):
            self.assertEqual(self.command("pimix-update"),
                             f"This is Pimix {running}, and the latest release is v0.0.1: there is nothing newer.\n")
        self.release("v12.10.3")
        offer = (f"Pimix v12.10.3 is available. This is {running}.\n"
                 "What is new: https://github.com/sg/pimix/releases/tag/v12.10.3\n")
        self.assertEqual(self.command("pimix-update -c; echo $?"), offer + "0\n")
        self.assertRegex(self.command("echo n | pimix-update; echo $?"), rf"^{re.escape(offer)}Download it .*\? \[y/N\] 0\n$")
        self.server.files = {}
        self.assertEqual(self.command("pimix-update; echo $?"), "wget: /latest: the server answered 404\n"
                         "pimix-update: cannot find out what the latest release is\n1\n")
        self.release("v12.10.3")
        self.assertEqual(self.command("umount /mnt/fat; pimix-update"),
                         offer + "pimix-update: /mnt/fat has to be mounted, and not read-only\n")
        self.assertEqual(self.command("pimix-update -x; echo $?"), "usage: pimix-update [-c]\n2\n")
        self.assertEqual(self.command("ls /tmp /var/lib/pimix | grep update"), "")

    def test_too_little_room(self):
        self.release("v9.0.0")
        self.begin(megabytes=62)
        self.assertRegex(self.command("pimix-update"),
                         r"(?m)^pimix-update: this needs 24 MB free on /mnt/sd, and there are \d+; nothing was changed$")

    def test_a_damaged_download(self):
        self.release("v9.0.0", b"x" + self.archive[1:])
        self.begin()
        self.install()
        self.sim.expect(r"pimix-update: the download is damaged; nothing was changed\n", timeout=60)
        self.sim.expect(r"# $", timeout=20)
        self.assertEqual(self.command(f"cat {APPS}/* /usr/bin/ed; ls {APPS} /var/lib/pimix"),
                         f"old\nan old one\n{APPS}:\n{IMAGE}.uf2\n\n/var/lib/pimix:\nfiles\n")

    def test_installing(self):
        self.release("v9.0.0")
        self.begin()
        for _ in range(2):
            # the second time, what was there before the first is still to be the old one
            self.install()
            self.sim.expect(r"Pimix v9\.0\.0 is on the card(?s:.*)Switch off now\? \[y/N\] $", timeout=60)
            self.sim.send("n\r")
            self.sim.expect(r"# $", timeout=20)
        self.assertEqual(self.command(f"cat {APPS}/{IMAGE}-old.uf2 /usr/bin/mine /home/note; ls /usr/bin/gone 2>&1 | wc -l; "
                                      f"ls {APPS} /var/lib/pimix"),
                         f"old\nthe user's\nkept\n1\n{APPS}:\n{IMAGE}-old.uf2\n{IMAGE}.uf2\n\n/var/lib/pimix:\nfiles\n")
        self.assertEqual(self.command("test -f /usr/bin/gone; echo $?"), "1\n")
        self.assertEqual(self.command("cat /usr/bin/ed /usr/share/new"), "a new one\nnew\n")
        self.assertEqual(self.command(f"cksum < {APPS}/{IMAGE}.uf2"), f"{cksum(self.uf2)} {len(self.uf2)}\n")
        self.sim.send("halt\r")
        self.sim.expect(r"The system has stopped\.\n", timeout=30)
        self.sim.close()
        self.assertEqual(cards.ext2_file(self.image, self.second, "var/lib/pimix/files").decode().split(), sorted(self.usr))
        self.assertEqual(cards.check_ext2(self.image, self.second)[0], 0)
        self.assertEqual(cards.check_fat(self.image, self.first)[0], 0)


if __name__ == "__main__":
    unittest.main()
