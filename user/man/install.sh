#!/bin/sh
# Lays out the manual pages in a tree as they go on the SD card's second partition, under usr/share/man: Pimix's
# own, and sbase's for each of its utilities that was built.
#
#   user/man/install.sh TREE SBASE_BIN_DIRECTORY
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
TREE=$1
BIN=$2

if [ -z "$TREE" ] || [ ! -d "$BIN" ]; then
    echo "usage: $0 TREE SBASE_BIN_DIRECTORY" >&2
    exit 1
fi
MAN=$TREE/usr/share/man
rm -rf "$MAN"
mkdir -p "$MAN/man1" "$MAN/man8"
for page in "$ROOT"/third_party/sbase/*.1; do
    if [ -e "$BIN/$(basename "$page" .1)" ]; then
        cp "$page" "$MAN/man1/"
    fi
done
# after sbase's, so that a page of Pimix's own is the one kept
cp "$ROOT"/user/man/man1/*.1 "$MAN/man1/"
cp "$ROOT"/user/man/man8/*.8 "$MAN/man8/"
