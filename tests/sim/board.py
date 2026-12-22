"""The board the tests are run for, which PIMIX_BOARD chooses as it does for build.sh, and what
that board has. A test that needs something a board may lack says so with needs()."""

import os
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
NAME = os.environ.get("PIMIX_BOARD", "plus2w")


class Plus2W:
    build, image = "build", "pimix.uf2"
    # what is given out to programs in KB, how its addresses begin, how the kernel says how much
    # there is, and the block cache in KB
    memory, memory_at, memory_line, cache = 8192, "11", "psram: 8192 KB", 512
    adc_pin = 42
    button = supply_voltage = scrollback = shells_on_every_terminal = room_for_pictures = trials = True


class Pico2W:
    build, image = "build-pico2w", "pimix-pico2w.uf2"
    memory, memory_at, memory_line, cache = 272, "20", "sram: 272 KB for programs", 48
    adc_pin = 28
    button = supply_voltage = scrollback = shells_on_every_terminal = room_for_pictures = trials = False


BOARD = {"plus2w": Plus2W, "pico2w": Pico2W}[NAME]
BUILD = os.path.join(REPO, BOARD.build)


def needs(what):
    """Skips a test on a board without something, which is one of the names set above."""
    return unittest.skipUnless(getattr(BOARD, what), f"the {NAME} board has no {what.replace('_', ' ')}")
