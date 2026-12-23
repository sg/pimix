#!/usr/bin/env python3
"""Prints how much flash and SRAM a kernel image uses.

    tools/memreport.py build/pimix-pim2w.elf
"""

import subprocess
import sys

# the stock uf2loader installs an image in the 4 MB of a Pico 2 less 8 KB for itself
FLASH_LIMIT = (4 * 1024 - 8) * 1024


def symbols(elf):
    out = subprocess.run(["arm-none-eabi-nm", elf], check=True, capture_output=True, text=True).stdout
    table = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3:
            table[parts[2]] = int(parts[0], 16)
    return table


def main():
    elf = sys.argv[1]
    sym = symbols(elf)
    flash = sym["__flash_binary_end"] - sym["__flash_binary_start"]
    data = sym["__data_end__"] - sym["__data_start__"]
    bss = sym["__bss_end__"] - sym["__bss_start__"]
    # everything from the start of SRAM that the image claims, the vector table included
    static = sym["__end__"] - 0x20000000
    heap = sym["__HeapLimit"] - sym["__end__"]
    stack = sym["__StackTop"] - sym["__StackBottom"]

    print(f"memory: flash {flash:,} of {FLASH_LIMIT:,} bytes ({100 * flash / FLASH_LIMIT:.1f}%)")
    print(f"memory: sram  {static:,} bytes of kernel data (initialised {data:,}, zeroed {bss:,}), "
          f"{stack:,} interrupt stack, {heap:,} left for the kernel heap "
          "and, on a board without PSRAM, programs")
    if flash > FLASH_LIMIT:
        sys.exit("memory: the image is too large for the uf2loader")


if __name__ == "__main__":
    main()
