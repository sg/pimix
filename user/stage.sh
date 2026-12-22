#!/bin/sh
# Puts together the directory that becomes the root of the boot archive.
#
#   user/stage.sh STAGE ROOT BOARD_ROOT PROGRAM_DIRECTORY... PROGRAM...
#
# STAGE is made afresh from the files under ROOT, then those under BOARD_ROOT if there is such a
# directory, and each program, or every program in a directory of them, goes into its bin.
set -e

STAGE=$1
ROOT=$2
BOARD_ROOT=$3
shift 3

rm -rf "$STAGE"
mkdir -p "$STAGE/bin"
cp -a "$ROOT/." "$STAGE/"
if [ -d "$BOARD_ROOT" ]; then
    cp -a "$BOARD_ROOT/." "$STAGE/"
fi
for item; do
    if [ -d "$item" ]; then
        cp -a "$item/." "$STAGE/bin/"
    else
        cp "$item" "$STAGE/bin/"
    fi
done
# made here because CMake cannot carry a file called [ in a list of dependencies
ln -s test "$STAGE/bin/["
# one program that goes by what it is called as
ln -s reboot "$STAGE/bin/halt"
ln -s reboot "$STAGE/bin/poweroff"
