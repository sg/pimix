# Third-party software

Pimix itself is under the MIT license; see [LICENSE](LICENSE). What comes from elsewhere keeps its own
license:

- sbase, which is fetched and not kept here: MIT/X Consortium.
- picolibc, likewise fetched: BSD.
- The C compiler on the card (matgla/tinycc, fetched): LGPL 2.1. Its library of helper
  functions (`libtcc1.a`) is linked into every program compiled on the device. Of its files,
  `libtcc1.c` allows that without conditions; the others carry no notice of their own and so
  come under the fork's LGPL 2.1, which asks that a program given to others with them in it
  can be linked again by whoever has it, for example by giving its object files too.
- `libgcc.a` on the card, which is GCC's and is copied from the build machine's
  arm-none-eabi-gcc: GPL 3 with the GCC Runtime Library Exception, under which programs linked
  with it are not bound by the GPL. The file itself is, and a card given to others should come
  with a way to get GCC's source (the Arm GNU Toolchain's sources, from Arm).
- Mbed TLS, fetched, which is built into `tls` in the firmware: Apache 2.0 (its authors offer GPL 2.0 or
  later as the other choice).
- The list of authorities that `tls` trusts (`third_party/cacert.pem`, fetched), which is Mozilla's as
  curl's authors publish it, unchanged: Mozilla Public License 2.0.
- Dropbear, fetched, which `ssh`, `scp`, `dropbearkey` and `dropbear` (the server that `sshd` starts) in
  the firmware are built from: MIT, with parts under other licenses that are as free, all given in its
  `LICENSE`. The LibTomCrypt and LibTomMath in it are in the public domain or under licenses of the same kind.
- Lua, fetched, which `lua` in the firmware is built from: MIT.
- lwIP, which is built into the kernel from the copy in the Pico SDK: BSD 3-clause.
- The radio's driver (cyw43-driver) and the radio's firmware, likewise from the Pico SDK and
  built into the kernel: under `LICENSE.RP` in the SDK's `lib/cyw43-driver`, which allows use
  and redistribution only with the RP2040 or another chip made by Raspberry Pi. None of it is
  kept here, but a built image contains it and carries that condition.
- `user/kilo`: BSD 2-clause, Salvatore Sanfilippo; see `user/kilo/LICENSE`. The changes are
  PicoCalc Lua's.
- `kernel/drivers/font.c`, the font the screen starts with, and `user/root/lib/fonts`:
  fonts that PicoCalc Lua ships in `sd_files/lua/fonts`, as it ships them. PicoCalc Lua is
  under the BSD 3-clause license given in `font.c`; it does not record where the fonts
  themselves come from.
