"""The board the tests are run for, which PIMIX_BOARD chooses as it does for build.sh, and what
that board has. A test that needs something a board may lack says so with needs()."""

import os
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
NAME = os.environ.get("PIMIX_BOARD", "plus2w")


class Plus2W:
    build, image = "build", "pimix-pim2w.uf2"
    # what is given out to programs in KB, how its addresses begin, how the kernel says how much
    # there is, and the block cache in KB
    memory, memory_at, memory_line, cache = 8192, "11", "psram: 8192 KB", 512
    # whether /tmp is on /dev/ram0 from the start, and how large that is
    tmp_on_ram0, ram0_sectors = False, 16384
    # whether the serial port has a shell only once Enter is pressed there
    serial_waits = False
    adc_pin = 42
    button = supply_voltage = trials = True
    # whether a file system with a journal is written through it
    journal = True
    # what has picocalc-sim be the board that is made without a radio: it knows the Pico 2, but not the
    # Pico Plus 2
    without_radio = ("--no-wifi",)
    large_shell = True
    greeting = "Welcome to Pimix.\n"


class Pico2W:
    build, image = "build-pico2w", "pimix-pico2w.uf2"
    memory, memory_at, memory_line, cache = 304, "20", "sram: 304 KB for programs", 48
    tmp_on_ram0, ram0_sectors = True, 16384 - 712 * 2
    serial_waits = True
    adc_pin = 28
    button = supply_voltage = trials = False
    journal = False
    without_radio = ("--board", "pico2")
    large_shell = False
    greeting = "\nPress Enter for a shell.\n\nWelcome to Pimix.\n"


BOARD = {"plus2w": Plus2W, "pico2w": Pico2W}[NAME]
# PIMIX_BUILD gives another build of the same board, such as one made to measure programs
BUILD = os.path.join(REPO, os.environ.get("PIMIX_BUILD", BOARD.build))


def needs(what):
    """Skips a test on a board without something, which is one of the names set above."""
    return unittest.skipUnless(getattr(BOARD, what), f"the {NAME} board has no {what.replace('_', ' ')}")
