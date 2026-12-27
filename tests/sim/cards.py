"""Makes the SD card images that picocalc-sim is given for a test."""

import os
import shutil
import struct
import subprocess
import sys
import tempfile

from board import BUILD, REPO

SECTOR = 512
# where partitioning tools put the first partition: 1 MB in
FIRST = 2048


def partitioned(path, megabytes=64, first_megabytes=40):
    """An image with a partition table and nothing else: a FAT32 partition and then a Linux
    one that takes the rest. Returns the two as (first sector, sectors)."""
    sectors = megabytes * 2048
    first = (FIRST, first_megabytes * 2048)
    second = (first[0] + first[1], sectors - first[0] - first[1])
    table = bytearray(SECTOR)
    for i, (kind, (start, count)) in enumerate(((0x0c, first), (0x83, second))):
        # the addresses in cylinders, heads and sectors are left as "too large to say"
        table[446 + 16 * i:462 + 16 * i] = struct.pack("<B3sB3sII", 0, b"\xfe\xff\xff", kind, b"\xfe\xff\xff",
                                                        start, count)
    table[510:512] = b"\x55\xaa"
    with open(path, "wb") as image:
        image.write(table)
        image.truncate(sectors * SECTOR)
    return first, second


def set_up(tree):
    """Marks a directory of files for a card as one that Pimix has set up already, so that a
    start with it asks nothing: its etc and root are used if it has them."""
    with open(os.path.join(tree, ".pimix"), "w") as f:
        f.write("format=1\n")
        for name in ("etc", "root"):
            f.write(f"{name}={'card' if os.path.isdir(os.path.join(tree, name)) else 'firmware'}\n")
    shipped = os.path.join(tree, "var", "lib", "pimix", "etc")
    if os.path.isdir(os.path.join(tree, "etc")) and not os.path.exists(shipped):
        shutil.copytree(os.path.join(BUILD, "user", "stage", "etc"), shipped)


def ext2(path, partition, tree=None, options=(), marked=True, kind="ext2"):
    """Makes an ext2 file system, or another of its kind, in a partition of an image, as (first
    sector, sectors), with the files of the directory tree in it if one is given."""
    start, count = partition
    if tree and marked:
        set_up(tree)
    command = ["/usr/sbin/mke2fs", "-q", "-F", "-t", kind, "-E", f"offset={start * SECTOR}", *options]
    if tree:
        command += ["-d", tree]
    subprocess.run(command + [path, f"{count // 2}k"], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def cut_off(path, partition, tree, commands, kind="ext4"):
    """Makes a file system in a partition whose power went after debugfs's commands had changed it,
    but with the changes in the journal alone."""
    with tempfile.TemporaryDirectory() as work:
        before, after, result = (os.path.join(work, name) for name in ("before", "after", "result"))
        subprocess.run(["/usr/sbin/mke2fs", "-q", "-F", "-t", kind, "-d", tree, before, f"{partition[1] // 2}k"],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        shutil.copy(before, after)
        subprocess.run(["/usr/sbin/debugfs", "-w", "-f", "-", after], input=commands, text=True, check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        sums = ["--csum", "3", "--bits64"] if kind == "ext4" else ["--csum", "0"]
        subprocess.run([sys.executable, os.path.join(REPO, "tests", "tools", "journal.py"), before, after, result, *sums],
                       check=True, stdout=subprocess.DEVNULL)
        with open(path, "r+b") as image, open(result, "rb") as made:
            image.seek(partition[0] * SECTOR)
            shutil.copyfileobj(made, image)


def with_programs(directory):
    """Makes card.img in a directory, with the programs in /usr/bin that user/on-card lists."""
    tree, image = os.path.join(directory, "tree"), os.path.join(directory, "card.img")
    shutil.copytree(os.path.join(BUILD, "user", "stage-card", "bin"), os.path.join(tree, "usr", "bin"))
    ext2(image, partitioned(image)[1], tree)
    return image


def have_dosfstools():
    return os.path.exists("/usr/sbin/mkfs.fat") and os.path.exists("/usr/sbin/fsck.fat")


def fat(path, partition):
    """Makes an empty FAT32 file system in a partition of an image."""
    start, count = partition
    subprocess.run(["/usr/sbin/mkfs.fat", "-F", "32", f"--offset={start}", path, str(count // 2)],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def check_fat(path, partition):
    """Has fsck.fat look at a partition of an image; returns its exit status and what it said."""
    done = _on_partition(path, partition, ["/usr/sbin/fsck.fat", "-n"])
    return done.returncode, (done.stdout + done.stderr).decode(errors="replace")


def _on_partition(path, partition, command):
    """Runs a command with a copy of one partition of an image as its last argument."""
    start, count = partition
    with tempfile.NamedTemporaryFile() as part:
        with open(path, "rb") as image:
            image.seek(start * SECTOR)
            part.write(image.read(count * SECTOR))
        part.flush()
        return subprocess.run(command + [part.name], capture_output=True)


def check_ext2(path, partition):
    """Has e2fsck look at a partition of an image; returns its exit status and what it said."""
    done = _on_partition(path, partition, ["/usr/sbin/e2fsck", "-f", "-n"])
    return done.returncode, (done.stdout + done.stderr).decode(errors="replace")


def ext2_state(path, partition):
    """What the file system in a partition says of itself: "clean", "not clean" and so on."""
    done = _on_partition(path, partition, ["/usr/sbin/dumpe2fs", "-h"])
    for line in done.stdout.decode(errors="replace").splitlines():
        if line.startswith("Filesystem state:"):
            return line.split(":", 1)[1].strip()
    return None


def ext2_file(path, partition, name):
    """The contents of a file in the file system in a partition, as debugfs reads them."""
    return _on_partition(path, partition, ["/usr/sbin/debugfs", "-R", f"cat {name}"]).stdout


def ext2_damage(path, partition, *requests):
    """Has debugfs make changes to the file system in a partition."""
    start, count = partition
    with tempfile.NamedTemporaryFile() as part, open(path, "r+b") as image:
        image.seek(start * SECTOR)
        part.write(image.read(count * SECTOR))
        part.flush()
        for request in requests:
            subprocess.run(["/usr/sbin/debugfs", "-w", "-R", request, part.name], check=True, capture_output=True)
        with open(part.name, "rb") as changed:
            image.seek(start * SECTOR)
            image.write(changed.read())
