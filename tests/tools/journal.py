#!/usr/bin/env python3
"""Puts the changes between two images of an ext3 or ext4 file system into the journal of the first,
as a computer leaves them whose power goes before they were written to their places.

  journal.py BEFORE AFTER OUTPUT [--csum 0|2|3] [--bits64] [--transactions N] [--start BLOCK]
             [--sequence N] [--revoke] [--tail] [--damage data|descriptor|commit]
             [--written PART --seed N]

--revoke adds a first transaction with nonsense for blocks that a later one revokes, --tail one at
the end that has no commit block. --written puts that part of the changes, chosen by the seed, in
their places as well, as is allowed once they are in the journal. --damage changes a byte in the
middle transaction."""

import argparse
import random
import re
import struct
import subprocess
import sys

MAGIC = 0xc03b3998
DESCRIPTOR, COMMIT, SUPER, REVOKE = 1, 2, 4, 5


def crc32c(crc, data, table=[]):
    if not table:
        for i in range(256):
            for _ in range(8):
                i = i >> 1 ^ (0x82f63b78 if i & 1 else 0)
            table.append(i)
    for byte in data:
        crc = table[(crc ^ byte) & 255] ^ crc >> 8
    return crc


def needs_recovery(image):
    features, = struct.unpack_from("<I", image, 1024 + 96)
    struct.pack_into("<I", image, 1024 + 96, features | 4)
    if struct.unpack_from("<I", image, 1024 + 100)[0] & 0x400:
        struct.pack_into("<I", image, 1024 + 1020, crc32c(0xffffffff, image[1024:2044]))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("before")
    parser.add_argument("after")
    parser.add_argument("output")
    parser.add_argument("--csum", type=int, default=3, choices=(0, 2, 3))
    parser.add_argument("--bits64", action="store_true")
    parser.add_argument("--transactions", type=int, default=3)
    parser.add_argument("--start", type=int, default=0)
    parser.add_argument("--sequence", type=int, default=77)
    parser.add_argument("--revoke", action="store_true")
    parser.add_argument("--tail", action="store_true")
    parser.add_argument("--damage", choices=("data", "descriptor", "commit"))
    parser.add_argument("--written", type=float, default=0)
    parser.add_argument("--seed", type=int, default=1)
    args = parser.parse_args()
    rnd = random.Random(args.seed)

    with open(args.before, "rb") as f:
        image = bytearray(f.read())
    with open(args.after, "rb") as f:
        after = bytearray(f.read())
    # what is journalled of a file system in use says that it is in use
    needs_recovery(after)
    size = 1024 << struct.unpack_from("<I", image, 1024 + 24)[0]

    said = subprocess.run(["/usr/sbin/debugfs", "-R", "stat <8>", args.before], capture_output=True, text=True).stdout
    said = said[re.search("EXTENTS:|BLOCKS:", said).end():]
    log = {}
    for first, last, place in re.findall(r"\((\d+)(?:-(\d+))?\):(\d+)", said):
        for n in range(int(first), int(last or first) + 1):
            log[n] = int(place) + n - int(first)
    head = log[0] * size
    maxlen, first = struct.unpack_from(">II", image, head + 16)
    places = set(log.values())
    changed = [n for n in range(len(image) // size)
               if n not in places and image[n * size:(n + 1) * size] != after[n * size:(n + 1) * size]]
    if not changed:
        sys.exit("journal.py: the images are the same")

    incompat = 1 | (2 if args.bits64 else 0) | {0: 0, 2: 8, 3: 16}[args.csum]
    seed = crc32c(0xffffffff, image[head + 48:head + 64])
    at = start = args.start or first

    def put(block):
        nonlocal at
        image[log[at] * size:(log[at] + 1) * size] = block
        at = first if at + 1 >= maxlen else at + 1

    def with_tail(block):
        block = bytearray(block.ljust(size, b"\0"))
        if args.csum:
            struct.pack_into(">I", block, size - 4, crc32c(seed, block))
        return block

    def descriptor(sequence, blocks, damage=None):
        """One descriptor block and the blocks after it, with as many of the list as it has room for."""
        room = size - (4 if args.csum else 0)
        tag = 16 if args.csum == 3 else 8 + (2 if args.csum == 2 else 0) + (4 if args.bits64 else 0)
        count = min(len(blocks), (room - 12 - 16) // tag)
        out, contents = bytearray(struct.pack(">III", MAGIC, DESCRIPTOR, sequence)), []
        for i, (number, data) in enumerate(blocks[:count]):
            flags = (2 if i else 0) | (8 if i == count - 1 else 0)
            if data[:4] == struct.pack(">I", MAGIC):
                flags |= 1
                data = bytes(4) + data[4:]
            contents.append(bytearray(data))
            crc = crc32c(crc32c(seed, struct.pack(">I", sequence)), data)
            if args.csum == 3:
                out += struct.pack(">IIII", number, flags, 0, crc)
            else:
                out += struct.pack(">IHH", number, crc & 0xffff if args.csum else 0, flags)
                # with this kind of checksum the tag is two bytes longer than what is in it
                out += bytes(tag - 8)
            if not i:
                out += image[head + 48:head + 64]
        out = with_tail(out)
        if damage == "descriptor":
            out[20] ^= 1
        if damage == "data":
            contents[len(contents) // 2][100] ^= 1
        put(out)
        for block in contents:
            put(block)
        return count

    def commit(sequence, damage=None):
        block = bytearray(struct.pack(">III", MAGIC, COMMIT, sequence).ljust(size, b"\0"))
        struct.pack_into(">QI", block, 48, 1700000000 + sequence, 0)
        if args.csum:
            struct.pack_into(">I", block, 16, crc32c(seed, block))
        if damage == "commit":
            block[50] ^= 1
        put(block)

    sequence = args.sequence
    revoked = []
    if args.revoke:
        spare = [n for n in range(len(image) // size // 2, len(image) // size) if n not in places and n not in changed]
        revoked = rnd.sample(spare, 40)
        descriptor(sequence, [(n, rnd.randbytes(size)) for n in revoked])
        commit(sequence)
        sequence = (sequence + 1) & 0xffffffff
    rnd.shuffle(changed)
    for t in range(args.transactions):
        mine = [(n, after[n * size:(n + 1) * size]) for n in changed[t::args.transactions]]
        damage = args.damage if t == args.transactions // 2 else None
        if t == 0 and revoked:
            width = 8 if args.bits64 else 4
            out = b"".join(n.to_bytes(width, "big") for n in revoked)
            put(with_tail(struct.pack(">IIII", MAGIC, REVOKE, sequence, 16 + len(out)) + out))
        while mine:
            mine = mine[descriptor(sequence, mine, damage):]
            damage = damage if damage == "commit" else None
        commit(sequence, damage)
        sequence = (sequence + 1) & 0xffffffff
    if args.tail:
        descriptor(sequence, [(n, rnd.randbytes(size)) for n in changed[:20]])
    used = (at - start) % (maxlen - first)

    struct.pack_into(">III", image, head, MAGIC, SUPER, 0)
    struct.pack_into(">II", image, head + 24, args.sequence, start)
    struct.pack_into(">I", image, head + 40, incompat)
    if args.csum:
        image[head + 80] = 4
        struct.pack_into(">I", image, head + 252, 0)
        struct.pack_into(">I", image, head + 252, crc32c(0xffffffff, image[head:head + 1024]))
    for n in changed:
        if rnd.random() < args.written:
            image[n * size:(n + 1) * size] = after[n * size:(n + 1) * size]
    needs_recovery(image)
    with open(args.output, "wb") as f:
        f.write(image)
    print(f"{len(changed)} blocks in {used} of the journal's {maxlen - first}")


main()
