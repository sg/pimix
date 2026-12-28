#!/bin/sh
# Builds Dropbear's ssh client, its server and its maker of keys for Pimix, as one program that
# goes by what it is called as, OUT/ssh, and its scp, OUT/scp.
#
#   user/ssh/build.sh OUT
set -e

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
dropbear=$root/third_party/dropbear
out=$1

rm -rf "$out"
mkdir -p "$out/crypt" "$out/math" "$out/src" "$out/copy"
out=$(cd "$out" && pwd)
# Dropbear's own way to let localoptions.h override each of its default options
sh "$dropbear/src/ifndef_wrapper.sh" < "$dropbear/src/default_options.h" > "$out/default_options_guard.h"

# Dropbear is not written for many warnings. The quicker code is worth its size, as a connection
# takes seconds.
flags="-O2 -w -fno-strict-overflow -I$here -isystem $here/include -I$out -I$dropbear/src
    -I$dropbear/libtomcrypt/src/headers -I$dropbear/libtommath -DLOCALOPTIONS_H_EXISTS"
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)

# compile DIRECTORY FLAG...: compiles the files listed on standard input into the directory
compile() {
    (cd "$out/$1" && shift && xargs -n 8 -P "$jobs" "$root/tools/pimix-cc" -c $flags "$@")
}

# those left out are programs that are not built, tables that other files include and what chacha.c replaces
find "$dropbear/src" -name '*.c' | grep -Ev '/(scp|scpmisc|progressmeter|dropbearconvert|keyimport|signkey_ossh)\.c$' |
    compile src -DDROPBEAR_CLIENT -DDROPBEAR_SERVER -DDROPBEAR_MULTI -DDBMULTI_dbclient -DDBMULTI_dropbear -DDBMULTI_dropbearkey
echo "$here/pimix.c" | compile src
printf '%s\n' "$here/chacha.c" "$here/chacha_block.S" | compile crypt
find "$dropbear/libtommath" -maxdepth 1 -name '*.c' | compile math
find "$dropbear/libtomcrypt/src" -name '*.c' | grep -Ev '(tab|/chacha_crypt)\.c$' | compile crypt -DLTC_SOURCE

"$root/tools/pimix-cc" -o "$out/ssh.elf" "$out"/src/*.o "$out"/crypt/*.o "$out"/math/*.o
arm-none-eabi-strip -o "$out/ssh" "$out/ssh.elf"

# not a part of the other, which is given far more memory than this needs
for name in scp scpmisc progressmeter atomicio dbctype; do echo "$dropbear/src/$name.c"; done |
    compile copy -DPROGRESS_METER
"$root/tools/pimix-cc" -o "$out/scp.elf" "$out"/copy/*.o
arm-none-eabi-strip -o "$out/scp" "$out/scp.elf"
