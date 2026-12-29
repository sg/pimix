#!/usr/bin/env python3
"""Damages FAT file systems at random, has fsck.fat put them right, and has Linux's fsck.fat judge.

    fsck_fat.py PROGRAM WORK SEED COUNT
"""
import os
import random
import shutil
import struct
import subprocess
import sys

program, work, seed, count = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
END = 0x0fffffff


def run(*args):
    done = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
    return done.returncode, done.stdout.decode(errors="replace")


class Volume:
    def __init__(self, data):
        self.d = data
        self.per, self.reserved, self.copies = data[13], struct.unpack_from("<H", data, 14)[0], data[16]
        small = struct.unpack_from("<H", data, 22)[0]
        self.fat32 = not small
        self.table = small or struct.unpack_from("<I", data, 36)[0]
        entries = struct.unpack_from("<H", data, 17)[0]
        total = struct.unpack_from("<H", data, 19)[0] or struct.unpack_from("<I", data, 32)[0]
        self.root_at = (self.reserved + self.copies * self.table) * 512
        self.data_at = self.root_at + entries * 32
        self.clusters = (total - self.data_at // 512) // self.per
        self.root = struct.unpack_from("<I", data, 44)[0] if self.fat32 else 0
        self.entries = entries
        self.size = self.per * 512
        self.next = 3

    def get(self, c, copy=0):
        at = (self.reserved + copy * self.table) * 512
        if self.fat32:
            return struct.unpack_from("<I", self.d, at + c * 4)[0] & END
        v = struct.unpack_from("<H", self.d, at + c * 2)[0]
        return v | 0x0fff0000 if v >= 0xfff7 else v

    def set(self, c, v, copies=None):
        for copy in range(self.copies) if copies is None else copies:
            at = (self.reserved + copy * self.table) * 512
            struct.pack_into("<I" if self.fat32 else "<H", self.d, at + c * (4 if self.fat32 else 2), v & (END if self.fat32 else 0xffff))

    def place(self, c):
        return self.data_at + (c - 2) * self.size

    def chain(self, c):
        found = []
        while 2 <= c < self.clusters + 2 and self.get(c) and c not in found and len(found) < 5000:
            found.append(c)
            c = self.get(c)
        return found

    def slots(self, first):
        """Where the slots of a directory are, up to its end."""
        if first:
            places = [self.place(c) + i for c in self.chain(first) for i in range(0, self.size, 32)]
        else:
            places = [self.root_at + i * 32 for i in range(self.entries)]
        for at in places:
            if not self.d[at]:
                return
            yield at

    def store(self, data):
        """Puts data in clusters and returns the first."""
        n = (len(data) + self.size - 1) // self.size
        for i in range(n):
            c = self.next + i
            piece = data[i * self.size:(i + 1) * self.size]
            self.d[self.place(c):self.place(c) + len(piece)] = piece
            self.set(c, END if i == n - 1 else c + 1)
        self.next += n
        return self.next - n if n else 0

    def fill(self, tree, parent=None):
        """Puts {name: bytes or another tree} in a new directory, and returns its first cluster."""
        def entry(name, attr, first, size):
            return struct.pack("<11sBBBHHHHHHHI", name, attr, 0, 0, 0x6000, 0x5a21, 0x5a21, first >> 16, 0x6000, 0x5a21, first & 0xffff, size)
        top = parent is None
        count = sum(1 + (len(name) + 12) // 13 for name in tree) + 2
        mine = self.root if top else self.next
        if not top:
            self.next += (count * 32 + self.size - 1) // self.size
            for c in range(mine, self.next):
                self.set(c, END if c == self.next - 1 else c + 1)
        data = b"" if top else entry(b".".ljust(11), 16, mine, 0) + entry(b"..".ljust(11), 16, parent, 0)
        for i, (name, what) in enumerate(tree.items()):
            is_dir = isinstance(what, dict)
            first = self.fill(what, 0 if top else mine) if is_dir else self.store(what)
            short = f"FILE{i:04}TXT".encode()
            total = 0
            for byte in short:
                total = ((total & 1) << 7) + (total >> 1) + byte & 255
            text = name.encode("utf-16-le")
            parts = (len(name) + 12) // 13
            text = text + (b"\0\0" if len(name) % 13 else b"")
            text = text.ljust(parts * 26, b"\xff")
            for k in range(parts, 0, -1):
                t = text[(k - 1) * 26:k * 26]
                data += bytes([k | (64 if k == parts else 0)]) + t[:10] + bytes([15, 0, total]) + t[10:22] + b"\0\0" + t[22:]
            data += entry(short, 16 if is_dir else 32, first, 0 if is_dir else len(what))
        if top and self.root and len(data) > self.size:
            rest = self.store(data[self.size:])
            self.set(self.root, rest)
            data = data[:self.size]
        start = self.root_at if top and not self.root else self.place(mine)
        self.d[start:start + len(data)] = data
        return mine

    def files(self, first=None, path="", depth=0):
        """Every entry: its place, path, first cluster, size, and whether it is a directory."""
        units = {}
        for at in self.slots(self.root if first is None else first):
            e = self.d[at:at + 32]
            if e[0] == 0xe5:
                units = {}
            elif e[11] & 0x3f == 0x0f:
                units[e[0] & 0x3f] = e[1:11] + e[14:26] + e[28:32]
            elif not e[11] & 8 and e[0] != 0x2e:
                name = b"".join(units[k] for k in sorted(units)).decode("utf-16-le", "replace").split("\0")[0] or e[:11].decode("latin-1")
                units = {}
                start = struct.unpack_from("<H", e, 26)[0] | (struct.unpack_from("<H", e, 20)[0] << 16 if self.fat32 else 0)
                yield at, path + "/" + name, start, struct.unpack_from("<I", e, 28)[0], bool(e[11] & 16)
                if e[11] & 16 and depth < 8:
                    yield from self.files(start, path + "/" + name, depth + 1)

    def contents(self):
        found = {}
        for _, path, first, size, is_dir in self.files():
            if not is_dir:
                data = b"".join(bytes(self.d[self.place(c):self.place(c) + self.size]) for c in self.chain(first)) if first else b""
                found.setdefault(path, data[:size])
        return found


def make(name, options, sectors, rng):
    tree = {}
    for i in range(60):
        at = tree
        for part in rng.choice(["", "one", "one/two", "Another directory", "one/two/three"]).split("/"):
            at = at.setdefault(part, {}) if part else at
        at[rng.choice([f"F{i}.TXT", f"A long name {i}.text", f"small{i}.c", f"\u00fcml\u00e4ut {i}"])] = rng.randbytes(
            rng.choice([0, 5, 512, 700, 4096, 9000, 40000]))
    image = os.path.join(work, name + ".img")
    subprocess.run(["mkfs.fat", *options, "-C", image, str(sectors // 2)], check=True, stdout=subprocess.DEVNULL)
    with open(image, "rb") as f:
        v = Volume(bytearray(f.read()))
    v.fill(tree)
    if v.fat32:
        struct.pack_into("<I", v.d, 512 + 488, sum(not v.get(c) for c in range(2, v.clusters + 2)))
    return bytes(v.d)


def damage(v, rng):
    """One thing that goes wrong, and its name."""
    everything = list(v.files())
    files = [e for e in everything if not e[4] and v.chain(e[2])]
    dirs = [e for e in everything if e[4] and v.chain(e[2])]
    at, path, first, size, _ = rng.choice(files)
    other = rng.choice(files)
    chain = v.chain(first)
    kind = rng.choice(["link", "free link", "loop", "shared", "same", "size", "bigger", "start", "dir start", "dots", "slot", "lost",
                       "copy", "second copy", "count", "junk", "dir dup", "long", "twice", "short name", "noise in a directory",
                       "free start", "no start", "no size"])
    if kind == "link":
        v.set(rng.choice(chain), v.clusters + 2 + rng.randrange(20))
    elif kind == "free link":
        v.set(chain[-1], next(c for c in range(2, v.clusters) if not v.get(c)))
    elif kind == "loop":
        v.set(chain[-1], rng.choice(chain))
    elif kind == "shared":
        v.set(rng.choice(chain), rng.choice(v.chain(other[2])))
    elif kind in ("same", "dir dup"):
        source = other if kind == "same" or not dirs else rng.choice(dirs)
        v.d[at + 11:at + 32] = v.d[source[0] + 11:source[0] + 32]
    elif kind == "size":
        struct.pack_into("<I", v.d, at + 28, rng.randrange(0, size + 1))
    elif kind == "bigger":
        struct.pack_into("<I", v.d, at + 28, size + rng.randrange(1, 100000))
    elif kind in ("start", "dir start"):
        entry = rng.choice(dirs)[0] if kind == "dir start" and dirs else at
        struct.pack_into("<H", v.d, entry + 26, rng.choice([0, 1, v.clusters + 5, rng.randrange(2, v.clusters)]) & 0xffff)
    elif kind in ("free start", "no start"):
        start = 0 if kind == "no start" else next(c for c in range(v.clusters, 2, -1) if not v.get(c))
        struct.pack_into("<H", v.d, at + 20, start >> 16)
        struct.pack_into("<H", v.d, at + 26, start & 0xffff)
    elif kind == "no size":
        struct.pack_into("<I", v.d, at + 28, 0)
    elif kind == "dots" and dirs:
        struct.pack_into("<H", v.d, v.place(rng.choice(dirs)[2]) + rng.choice([26, 58]), rng.randrange(0, 200))
    elif kind == "slot":
        v.d[at + rng.randrange(32)] ^= 1 << rng.randrange(8)
    elif kind == "lost":
        v.d[at] = 0xe5
    elif kind in ("copy", "second copy"):
        sector = (v.reserved + (kind != "copy") * v.table) * 512 + rng.randrange(min(v.table, 4)) * 512
        for i in range(8 if sector == v.reserved * 512 else 0, 512):
            v.d[sector + i] = rng.randrange(256)
    elif kind == "count" and v.fat32:
        struct.pack_into("<I", v.d, 512 + 488, rng.randrange(1 << 32))
    elif kind == "junk" and dirs:
        start = v.place(rng.choice(dirs)[2])
        v.d[start:start + 512] = rng.randbytes(512)
    elif kind == "long":
        places = [p for p in v.slots(v.root) if v.d[p + 11] == 15]
        if places:
            v.d[rng.choice(places)] = rng.choice([0xe5, 0x41, 0x03])
    elif kind in ("twice", "short name"):
        v.d[at:at + 11] = v.d[other[0]:other[0] + 11] if kind == "twice" else bytes(rng.choice(b"ABC \x01/\xe9") for _ in range(11))
    elif kind == "noise in a directory" and dirs:
        # not past the end of its entries, where nothing counts, though Linux's fsck.fat looks there too
        places = list(v.slots(rng.choice(dirs)[2]))[2:]
        for _ in range(4 if places else 0):
            slot, byte = rng.choice(places), rng.randrange(32)
            v.d[slot + byte] = rng.randrange(1 if byte == 0 else 0, 256)
    return kind


def main():
    rng = random.Random(seed)
    volumes = [make("fat16", ["-F", "16", "-s", "4"], 20480, rng), make("fat32", ["-F", "32", "-s", "1"], 72000, rng),
               make("large", ["-F", "16", "-s", "32"], 140000, rng)]
    for i, whole in enumerate(volumes):
        path = os.path.join(work, f"whole{i}")
        with open(path, "wb") as f:
            f.write(whole)
        if run(program, "-f", "-n", path)[0] or run("fsck.fat", "-n", path)[0]:
            sys.exit("a whole file system was found wrong:\n" + run(program, "-f", "-n", path)[1] + run("fsck.fat", "-n", path)[1])
    path = os.path.join(work, "damaged")
    for turn in range(count):
        whole = rng.choice(volumes)
        v = Volume(bytearray(whole))
        kinds = [damage(v, rng) for _ in range(rng.choice([1, 1, 2, 4]))]
        # not unmounted either
        v.set(1, v.get(1) & (0x07ffffff if v.fat32 else 0x7fff))
        before = v.contents()
        for options in (["-p"], ["-y"], ["-y", "-s"]):
            with open(path, "wb") as f:
                f.write(v.d)
            status, said = run(program, *options, path)
            told = said if len(said) < 1500 else said[:700] + "...\n" + said[-700:]
            told = f"seed {seed}, turn {turn}, {kinds}, {options}:\n{told}"
            # with little memory, clusters that two files have are left as well
            if run(program, "-f", "-n", path)[0] not in (0, 4):
                sys.exit(f"{told}with -n it does not end as it should")
            if status not in ((1, 4) if options == ["-p"] or "too little memory" in said else (1,)):
                sys.exit(f"{told}status {status}")
            again, more = run(program, "-f", "-n", path)
            judged, report = run("fsck.fat", "-n", path)
            # clusters that there was too little memory to save are left, and are no reason to stop
            unsaved = options == ["-p"] and "too little memory here to save" in said
            if status == 1 and (again or judged) and not unsaved:
                shutil.copy(path, path + ".bad")
                sys.exit(f"{told}after it: {again}\n{more}and Linux's: {judged}\n{report}")
            if status == 4 and not again:
                sys.exit(f"{told}said to be left, but nothing is")
            with open(path, "rb") as f:
                after = Volume(bytearray(f.read())).contents()
            if options == ["-p"] and len(kinds) == 1 and kinds[0] in ("free start", "no start", "no size"):
                ends = Volume(bytearray(open(path, "rb").read()))
                for name, text in Volume(bytearray(whole)).contents().items():
                    if not text or before.get(name) == text:
                        continue
                    if unsaved:
                        kept = bytes(ends.d).find(text[:512]) >= 0 and sum(map(bool, map(ends.get, range(2, ends.clusters + 2)))) == \
                            sum(map(bool, map(v.get, range(2, v.clusters + 2))))
                    else:
                        kept = any(t.startswith(text) for t in after.values())
                    if not kept:
                        sys.exit(f"{told}the contents of {name} were not saved")
            # what could be read before still can be, but for what the repairs without -p may take
            if kinds in (["copy"], ["second copy"], ["count"], ["dots"]) and after != Volume(bytearray(whole)).contents():
                sys.exit(f"{told}files are not as they were")
            if options == ["-p"] and "copy" not in kinds:
                texts = set(after.values())
                gone = [name for name, text in before.items() if text and text not in texts and
                        not any(t and text.startswith(t) for t in texts)]
                if gone:
                    sys.exit(f"{told}contents gone: {gone}")
    print(f"fsck.fat, seed {seed}: ok")


main()
