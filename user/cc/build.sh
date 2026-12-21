#!/bin/sh
# Builds the C compiler that runs on Pimix, and lays it out with the headers and libraries that
# programs compiled with it need, as they go on the SD card:
#
#   TREE/usr/lib/tcc/tcc            the compiler, which cc runs
#   TREE/usr/lib/tcc/include        the compiler's own headers (stdarg.h, stddef.h and others)
#   TREE/usr/lib/pimix/include      Pimix's additions to the C library's headers
#   TREE/usr/include                the C library's headers
#   TREE/usr/lib/*.a, crt0.o        the C library, the compiler's helpers and GCC's
#
#   user/cc/build.sh WORK_DIRECTORY TREE
#
# The compiler is compiled with the commands of its own makefile, which needs
# third_party/fetch.sh to have configured it and built it for this machine. It is not compiled
# again while it is newer than its sources. PIMIX_SYSROOT is where the Pimix C library is.
set -e

WORK=$(mkdir -p "$1" && cd "$1" && pwd)
TREE=$(mkdir -p "$2" && cd "$2" && pwd)
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
TCC=$ROOT/third_party/tinycc
CC=$ROOT/tools/pimix-cc
SYSROOT=${PIMIX_SYSROOT:-$ROOT/build/sysroot}
export PIMIX_SYSROOT=$SYSROOT

if [ ! -x "$TCC/armv8m-tcc" ]; then
    echo "user/cc/build.sh: the compiler is missing; run third_party/fetch.sh" >&2
    exit 1
fi

# Built for Pimix it has one thread, loads nothing at run time and keeps none of its debugging
# aids; the third is 17 KB and the others need what Pimix does not have.
EXTRA="-Os -w -DCONFIG_TCC_STATIC -DCONFIG_TCC_SEMLOCK=0 -DCONFIG_TCC_DEBUG_ENV=0 -DCONFIG_TCC_BCHECK_CROSS=0"
if [ ! -f "$WORK/tcc" ] || [ -n "$(find "$TCC/source" "$TCC/include" -newer "$WORK/tcc" | head -n 1)" ]; then
    rm -rf "$WORK/obj"
    mkdir -p "$WORK/obj"
    commands=$WORK/compile.sh
    : > "$commands"
    n=0
    (cd "$TCC" && make -n -B armv8m-tcc 2>/dev/null) | grep ' -c ' | while IFS= read -r line; do
        n=$((n + 1))
        # each command is the fork's own, with Pimix's compiler and options in place of its
        line=$(printf '%s\n' "$line" | sed -E "s|^gcc |$CC |; s| -o [^ ]+||; s|-Werror||g;
            s|-DCONFIG_TCC_DEBUG ||g; s|-DCONFIG_TCC_BCHECK_CROSS=1||g; s|\$| $EXTRA -o $WORK/obj/$n.o|")
        case "$line" in
            # the one file that its makefile compiles from its own directory
            *" -c arm-thumb-asm.c"*) line="cd $TCC/source/backend/arch/arm/thumb && $line" ;;
            *) line="cd $TCC && $line" ;;
        esac
        printf '%s\n' "$line" >> "$commands"
    done
    if [ ! -s "$commands" ]; then
        echo "user/cc/build.sh: the compiler's makefile gave no commands" >&2
        exit 1
    fi
    tr '\n' '\0' < "$commands" | xargs -0 -P "$(nproc)" -n 1 sh -c
    "$CC" -o "$WORK/tcc.elf" "$WORK"/obj/*.o -lm
    arm-none-eabi-strip -o "$WORK/tcc" "$WORK/tcc.elf"
    # a file with all of the C library's headers took 600 KB, and a program of 4000 lines more
    "$ROOT/tools/chmem" 2M "$WORK/tcc" > /dev/null
fi

# The compiler's helpers, compiled by its build for this machine as cc compiles programs, so
# that they reach their data through r9. They take no exclusive loads or stores, which never
# succeed in PSRAM.
FLAGS="-ccompat -fpic -mpic-data-is-text-relative -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -nostdinc
    -D__pimix__=1 -DTCC_ATOMICS_PLAIN -I$TCC/include -I$SYSROOT/pimix-include -I$SYSROOT/include"
rm -rf "$WORK/libtcc1"
mkdir -p "$WORK/libtcc1"
LIBGCC=$(arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -print-libgcc-file-name)
# Some of the helpers are also in GCC's library or the C library, both of which a program can
# need a member of that defines one. Those copies are made weak, so that either can be linked
# without the two clashing; both follow the ARM ABI, so which one a program gets does not matter.
arm-none-eabi-nm -g --defined-only "$LIBGCC" "$SYSROOT/lib/libc.a" 2>/dev/null |
    awk 'NF == 3 { print $3 }' | sort -u > "$WORK/elsewhere.txt"
for source in libtcc1.c alloca.S armeabi.c armeabi_divmod.S va_list.c builtin.c arm_string.S \
              arm_mem.S arm_copystub.S armv8m_atomic.S; do
    object=$WORK/libtcc1/${source%.*}.o
    "$TCC/armv8m-tcc" $FLAGS -c "$TCC/lib/$source" -o "$object"
    arm-none-eabi-objcopy --weaken-symbols="$WORK/elsewhere.txt" "$object"
done
rm -f "$WORK/libtcc1.a"
arm-none-eabi-ar rcsD "$WORK/libtcc1.a" "$WORK"/libtcc1/*.o

lib=$TREE/usr/lib
rm -rf "$lib/tcc" "$lib/pimix" "$TREE/usr/include"
mkdir -p "$lib/tcc" "$lib/pimix" "$TREE/usr/include"
cp "$WORK/tcc" "$lib/tcc/tcc"
cp -R "$TCC/include" "$lib/tcc/include"
rm -f "$lib/tcc/include/libtcc.h" "$lib/tcc/include/yasc.h"
cp -R "$SYSROOT/pimix-include" "$lib/pimix/include"
cp -R "$SYSROOT/include/." "$TREE/usr/include/"
cp "$SYSROOT/lib/crt0.o" "$WORK/libtcc1.a" "$lib/"
# without their debugging information the libraries take a third of the room
for archive in libc.a libm.a libpimix.a; do
    arm-none-eabi-strip -g -o "$lib/$archive" "$SYSROOT/lib/$archive"
done
arm-none-eabi-strip -g -o "$lib/libgcc.a" "$LIBGCC"
