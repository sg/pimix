"""Makes files of the kinds that file knows, and checks what it says of each; then cuts them short and
changes bytes in them, which it has to survive whatever it then says. Run by file.sh."""

import bz2
import gzip
import io
import lzma
import os
import random
import socket
import struct
import subprocess
import sys
import tarfile
import tempfile
import wave
import zipfile
import zlib

FILE, ROOT = sys.argv[1], sys.argv[2]
failed = False


def run(*args, **kw):
    done = subprocess.run([FILE, *args], capture_output=True, **kw)
    return done.returncode, done.stdout.decode("utf-8", "replace"), done.stderr.decode("utf-8", "replace")


def check(name, wanted, got):
    global failed
    print(f"file, {name}: " + ("ok" if got == wanted else "FAILED"))
    if got != wanted:
        print(f"--- wanted\n{wanted}\n--- got\n{got}")
        failed = True


def png(width, height):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(b"\0" * (width * 3 + 1) * height)) + chunk(b"IEND", b""))


def wav():
    out = io.BytesIO()
    with wave.open(out, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(8000)
        w.writeframes(bytes(8000 * 4 * 65))
    return out.getvalue()


def tar():
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w") as t:
        t.addfile(tarfile.TarInfo("a"))
    return out.getvalue()


def zipped():
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w") as z:
        z.writestr("a", "text")
    return out.getvalue()


def elf32(machine=40, kind=3, symbols=False, allowance=26 << 10, least=0, interpreter=False):
    parts = [(1, 0, 5), (1, 0, 6), (2, 0, 6), (0x6474e551, allowance, 6)] + ([(3, 0, 4)] if interpreter else [])
    phdrs = b"".join(struct.pack("<8I", t, 0, 0, least if t > 9 else 0, 0, size, flags, 0) for t, size, flags in parts)
    sections = b"".join(struct.pack("<10I", 0, t, *[0] * 8) for t in ([0, 1, 2] if symbols else [0, 1]))
    return (b"\177ELF\1\1\1" + bytes(9) + struct.pack("<HHIIIIIHHHHHH", kind, machine, 1, 0, 52, 52 + len(phdrs), 0, 52, 32,
            len(parts), 40, len(sections) // 40, 0) + phdrs + sections)


def uf2(*families):
    return b"".join(struct.pack("<8I", 0x0a324655, 0x9e5d5157, 0x2000, 0, 256, i, 8, f) + bytes(476) + struct.pack("<I", 0x0ab16f30)
                    for i, f in enumerate(families))


def made(size, *command):
    """What a program that makes file systems leaves in an image, or None if it is not here."""
    with tempfile.NamedTemporaryFile() as f:
        f.truncate(size)
        env = dict(os.environ, PATH=os.environ["PATH"] + ":/sbin:/usr/sbin")
        try:
            subprocess.run([*command, f.name], check=True, capture_output=True, env=env)
        except FileNotFoundError:
            return None
        return f.read()


jpeg = (b"\xff\xd8\xff\xe0" + struct.pack(">H", 5000) + bytes(4998) + b"\xff\xc0" + struct.pack(">HBHH", 17, 8, 240, 320) + bytes(12) +
        b"\xff\xd9")
table = bytes(446) + bytes([0x80, 0, 0, 0, 12]) + bytes(11) + bytes([0, 0, 0, 0, 0x83]) + bytes(11) + bytes(32) + b"\x55\xaa"
with open(os.path.join(ROOT, "user/root/lib/fonts/6x10.fnt"), "rb") as font:
    FONT = font.read()

KINDS = {
    "empty": (b"", "empty"),
    "pimix": (elf32(), "Pimix program (ARM ELF), 26 KB for heap and stack, stripped"),
    "least": (elf32(allowance=104 << 10, least=24 << 10),
              "Pimix program (ARM ELF), 104 KB for heap and stack or as little as 24 KB, stripped"),
    "symbols": (elf32(symbols=True, allowance=0), "Pimix program (ARM ELF), with symbols"),
    "linux": (elf32(interpreter=True), "ELF 32-bit program for ARM, stripped"),
    "object": (elf32(kind=1), "ELF 32-bit object file for ARM"),
    "firmware": (uf2(0xe48bff57, *[0xe48bff59] * 8), "UF2 firmware for RP2350, ARM, 2 KB"),
    "pico": (uf2(*[0xe48bff56] * 8), "UF2 firmware for RP2040, 2 KB"),
    "png": (png(320, 200), "PNG image, 320 x 200, 8-bit RGB"),
    "gif": (b"GIF89a" + struct.pack("<HH", 32, 16) + bytes(9), "GIF image, 32 x 16"),
    "bmp": (b"BM" + bytes(12) + struct.pack("<IiiHH", 40, 64, -48, 1, 16) + bytes(24), "BMP image, 64 x 48, 16-bit"),
    "jpeg": (jpeg, "JPEG image, 320 x 240"),
    "wav": (wav(), "WAV sound, 16-bit stereo, 8000 Hz, 1:05 long"),
    "mp3": (b"\xff\xfb\x90\x64" + bytes(400), "MP3 sound"),
    "tar": (tar(), "tar archive"),
    "zip": (zipped(), "zip archive"),
    "gzip": (gzip.compress(b"text"), "gzip compressed data"),
    "gzip-name": (b"\x1f\x8b\x08\x08" + bytes(6) + b"a\x1b[31m.txt\0" + bytes(9), "gzip compressed data, was a?[31m.txt"),
    "bzip2": (bz2.compress(b"text"), "bzip2 compressed data"),
    "xz": (lzma.compress(b"text"), "xz compressed data"),
    "ar": (b"!<arch>\n", "ar archive"),
    "pdf": (b"%PDF-1.4\n", "PDF document"),
    "font": (FONT, "screen font, 6 x 10, 255 characters"),
    "disk": (table, "disk with 2 partitions"),
    "sh": (b"#! /bin/sh -e\necho\n", "script for /bin/sh -e, ASCII text"),
    "c": (b"/* a */\n#include <stdio.h>\n\nint main(void)\n{\n}\n", "C source, ASCII text"),
    "lua": (b"-- a\nlocal a = 1\nlocal function b()\nend\n", "Lua source, ASCII text"),
    "python": (b'"""A."""\nimport os\n\ndef a(b):\n    pass\n', "Python source, ASCII text"),
    "make": (b"all: a\n\na: a.c\n\tcc -o a a.c\n", "makefile, ASCII text"),
    "json": (b'{ "a": 1 }\n', "JSON, ASCII text"),
    "html": (b"<!DOCTYPE html>\n<html>\n", "HTML, ASCII text"),
    "mdoc": (b'.\\" a\n.Dd December 23, 2026\n', "manual page (mdoc), ASCII text"),
    "prose": (b"import is a word that\nfrom time to time begins a line, as\nlocal ones do:\n\tnothing more.\n", "ASCII text"),
    "utf8": ("na\u00efve\n".encode(), "UTF-8 text"),
    # a character cut in two where what is looked at ends
    "utf8-long": (b"a" * 4095 + "\u00ef\n".encode(), "UTF-8 text"),
    "latin1": ("na\u00efve\n".encode("latin-1"), "ISO-8859 text"),
    "utf16": ("text".encode("utf-16"), "UTF-16 text"),
    "crlf": (b"a\r\nb\r\n", "ASCII text, with CR LF line ends"),
    "mixed": (b"a\r\nb\n", "ASCII text, with some CR LF line ends"),
    "escapes": (b"\x1b[1mbold\x1b[m\n", "ASCII text, with escape sequences"),
    "zero": (bytes(3000), "data"),
    "binary": (b"text\0text", "data"),
}
for name, size, wanted, command in (
        ("ext2", 2 << 20, "ext2 file system, 2048 KB, labelled card", ("mke2fs", "-q", "-F", "-t", "ext2", "-L", "card")),
        ("ext4", 16 << 20, "ext4 file system, 16384 KB", ("mke2fs", "-q", "-F", "-t", "ext4")),
        ("fat16", 16 << 20, "FAT16 file system, labelled BOOT", ("mkfs.fat", "-F", "16", "-n", "BOOT")),
        ("fat32", 64 << 20, "FAT32 file system", ("mkfs.fat", "-F", "32"))):
    image = made(size, *command)
    if image is None:
        print(f"file, {name}: skipped, as there is no {command[0]} here")
    else:
        KINDS[name] = image[:1 << 20], wanted

with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    for name, (data, wanted) in KINDS.items():
        with open(name, "wb") as f:
            f.write(data)
        check(name, (0, wanted + "\n", ""), run("-b", name))
    for name in ("empty", "png", "crlf", "utf8-long"):
        check(name + " from a pipe", KINDS[name][1] + "\n", run("-b", "-", input=KINDS[name][0])[1])

    os.mkdir("dir")
    os.symlink("sh", "link")
    os.symlink("none", "lost")
    os.mkfifo("fifo")
    with socket.socket(socket.AF_UNIX) as s:
        s.bind("socket")
    check("the names", (0, "dir:    directory\nlink:   symbolic link to sh\nlost:   broken symbolic link to none\n"
                        "fifo:   fifo (named pipe)\nsocket: socket\nnone:   cannot open: No such file or directory\n", ""),
          run("dir", "link", "lost", "fifo", "socket", "none"))
    check("links followed", "link: script for /bin/sh -e, ASCII text\nlost: broken symbolic link to none\n", run("-L", "link", "lost")[1])
    check("a device", "character special (1/3)\n", run("-b", "/dev/null")[1])
    os.chmod("sh", 0o4755)
    check("a setuid program", "setuid script for /bin/sh -e, ASCII text\n", run("-b", "sh")[1])
    check("no arguments", (1, "", "usage: file [-bhLs] file ...\n"), run())
    check("a wrong option", 1, run("-z", "sh")[0])

    # the same each time, so that one that fails can be looked at
    chance = random.Random(1)
    names = []
    for name, (data, _) in KINDS.items():
        data = data[:8192]
        for i in range(60):
            part = bytearray(data[:chance.randrange(len(data) + 1)] if i % 2 else data)
            for _ in range(chance.randrange(1, 9)):
                if part:
                    part[chance.randrange(min(len(part), chance.choice((64, 600, 8192))))] = chance.choice((0, 0xff, chance.randrange(256)))
            names.append(f"damaged-{name}-{i}")
            with open(names[-1], "wb") as f:
                f.write(part)
    status, out, err = run(*names)
    check(f"{len(names)} damaged files", (0, len(names), ""), (status, out.count("\n"), err))
    check("no control characters in what is said", [], [c for c in out if ord(c) < 32 and c != "\n"])
sys.exit(failed)
