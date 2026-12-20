#!/bin/sh
# Builds the Pimix part of the C library (system calls, program start-up, and the POSIX
# functions picolibc leaves to the operating system) and installs it into the sysroot.
set -e

cd "$(dirname "$0")/../.."
BUILD_DIR=${BUILD_DIR:-build}
case "$BUILD_DIR" in
    /*) ;;
    *) BUILD_DIR=$(pwd)/$BUILD_DIR ;;
esac
SYSROOT=$BUILD_DIR/sysroot
OBJ=$BUILD_DIR/libpimix
SRC=lib/pimix

mkdir -p "$OBJ" "$SYSROOT/lib" "$SYSROOT/include/pimix"
cp include/pimix/*.h "$SYSROOT/include/pimix/"
# headers that add to picolibc's own of the same name, searched before them
rm -rf "$SYSROOT/pimix-include"
cp -r "$SRC/include" "$SYSROOT/pimix-include"
cp "$SRC/pimix.ld" "$SYSROOT/lib/pimix.ld"

# the flags must be those tools/pimix-cc gives every program
FLAGS="-mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -fPIE -msingle-pic-base
    -mpic-register=r9 -mno-pic-data-is-text-relative -fno-short-enums -ffunction-sections
    -fdata-sections -D__pimix__=1 -D_POSIX_MONOTONIC_CLOCK=200112L -Os -Wall -Wextra -Werror
    -isystem $SYSROOT/pimix-include -isystem $SYSROOT/include"

objects=""
for source in "$SRC"/*.c "$SRC"/*.S; do
    name=$(basename "$source")
    object=$OBJ/${name%.*}.o
    arm-none-eabi-gcc $FLAGS -c "$source" -o "$object"
    case "$name" in
        crt0.S) cp "$object" "$SYSROOT/lib/crt0.o" ;;
        *) objects="$objects $object" ;;
    esac
done
rm -f "$SYSROOT/lib/libpimix.a"
arm-none-eabi-ar rcs "$SYSROOT/lib/libpimix.a" $objects
