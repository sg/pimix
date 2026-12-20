"""Reads what the PicoCalc's screen shows from a PNG that picocalc-sim saved: the pixels, and
the text they spell in the console's font."""

import os
import re
import struct
import zlib

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def read_png(path):
    """Returns the width, the height and the rows of (r, g, b) pixels of an 8-bit PNG that is
    not interlaced, which is the only kind picocalc-sim writes."""
    with open(path, "rb") as f:
        data = f.read()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", path
    pos, packed = 8, b""
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            width, height, depth, colour, _, _, interlace = struct.unpack(">IIBBBBB", body)
            assert depth == 8 and colour in (2, 6) and not interlace, (depth, colour, interlace)
            size = 3 if colour == 2 else 4
        elif kind == b"IDAT":
            packed += body
    raw = zlib.decompress(packed)
    stride = width * size
    rows, before = [], bytearray(stride)
    for y in range(height):
        start = y * (stride + 1)
        kind, line = raw[start], bytearray(raw[start + 1:start + 1 + stride])
        for i in range(stride):
            left = line[i - size] if i >= size else 0
            up = before[i]
            corner = before[i - size] if i >= size else 0
            if kind == 1:
                line[i] = (line[i] + left) & 255
            elif kind == 2:
                line[i] = (line[i] + up) & 255
            elif kind == 3:
                line[i] = (line[i] + (left + up) // 2) & 255
            elif kind == 4:
                nearest = min((left, up, corner), key=lambda v: abs(left + up - corner - v))
                line[i] = (line[i] + nearest) & 255
        rows.append([tuple(line[x * size:x * size + 3]) for x in range(width)])
        before = line
    return width, height, rows


def default_font():
    """The font the console starts with, as the kernel has it: (width, height, glyphs), each
    glyph a tuple of its rows."""
    with open(os.path.join(REPO, "kernel", "drivers", "font.c")) as f:
        source = f.read()
    table = source[source.index("rows[256 * 8]"):]
    values = [int(v, 16) for v in re.findall(r"0x([0-9a-f]{2})", table)]
    assert len(values) == 256 * 8
    return 6, 8, [tuple(values[g * 8:g * 8 + 8]) for g in range(256)]


def read_fnt(path):
    """A font file as picocalc_lua and setfont read them."""
    with open(path, "rb") as f:
        data = f.read()
    count, first, width, height, size = data[2], data[3], data[4], data[5], data[6]
    assert size == height and width <= 8, path
    glyphs = [(0,) * height] * 256
    for g in range(count):
        glyphs[first + g] = tuple(data[7 + g * size:7 + (g + 1) * size])
    return width, height, glyphs


class Screen:
    """The text on the screen, a string for each row of characters, each place read as the
    first character whose glyph matches its pixels and '?' if none does. A place counts as
    ink where its pixel differs from the colour most common in it."""

    def __init__(self, path, font=None):
        self.width, self.height, self.pixels = read_png(path)
        self.glyph_width, self.glyph_height, glyphs = font or default_font()
        # printable ASCII first, so that a glyph the font has twice reads as its ASCII character
        order = list(range(32, 127)) + list(range(0, 32)) + list(range(127, 256))
        self._codes = {}
        for code in order:
            self._codes.setdefault(glyphs[code], code)
            # a place drawn with its colours exchanged, as under the cursor, reads the same
            mask = (0xff << (8 - self.glyph_width)) & 0xff
            self._codes.setdefault(tuple(~row & mask for row in glyphs[code]), code)
        self.cols = self.width // self.glyph_width
        self.rows = self.height // self.glyph_height
        self.codes = [[self._read(x, y) for x in range(self.cols)] for y in range(self.rows)]
        self.lines = ["".join(chr(c) if 32 <= c < 127 else "?" for c in row).rstrip() for row in self.codes]
        # without the empty rows below the last that has anything on it
        self.text = "\n".join(self.lines).rstrip("\n")

    def cell(self, col, row):
        """The pixels of one place, row by row."""
        x0, y0 = col * self.glyph_width, row * self.glyph_height
        return [self.pixels[y0 + y][x0:x0 + self.glyph_width] for y in range(self.glyph_height)]

    def colours(self, col, row):
        """The paper and ink of one place: its most common colour and its next."""
        counts = {}
        for line in self.cell(col, row):
            for p in line:
                counts[p] = counts.get(p, 0) + 1
        ranked = sorted(counts, key=counts.get, reverse=True)
        return ranked[0], ranked[1] if len(ranked) > 1 else ranked[0]

    def _read(self, col, row):
        cell = self.cell(col, row)
        paper = self.colours(col, row)[0]
        bits = tuple(sum(0x80 >> x for x, p in enumerate(line) if p != paper) for line in cell)
        return self._codes.get(bits, -1)
