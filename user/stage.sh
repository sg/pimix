#!/bin/sh
# Puts together the directory that becomes the root of the boot archive.
#
#   user/stage.sh STAGE ROOT BOARD PROGRAM_DIRECTORY... PROGRAM...
#
# STAGE is made afresh from the files under ROOT, then those under BOARD/root if there is such a
# directory, and each program, or every program in a directory of them, goes into its bin.
# BOARD/memory says what heap and stack programs are to be given, with * for those not there.
# The programs that user/on-card lists go into STAGE-card/bin instead, for the SD card.
set -e

STAGE=$1
ROOT=$2
BOARD=$3
shift 3

rm -rf "$STAGE" "$STAGE-card"
mkdir -p "$STAGE/bin" "$STAGE-card/bin"
cp -a "$ROOT/." "$STAGE/"
if [ -d "$BOARD/root" ]; then
    cp -a "$BOARD/root/." "$STAGE/"
fi
for item; do
    if [ -d "$item" ]; then
        cp -a "$item/." "$STAGE/bin/"
    else
        cp "$item" "$STAGE/bin/"
    fi
done
# whose word is taken for who a server is
mkdir -p "$STAGE/lib/ssl"
cp "$(dirname "$0")/../third_party/cacert.pem" "$STAGE/lib/ssl/cert.pem"
CHMEM=$(dirname "$0")/../tools/chmem
while read -r program size; do
    case "$program" in
    '' | '#'*) ;;
    '*') find "$STAGE/bin" -type f -exec "$CHMEM" "$size" {} + > /dev/null ;;
    *) "$CHMEM" "$size" "$STAGE/bin/$program" > /dev/null ;;
    esac
done < "$BOARD/memory"
# after chmem, which takes only programs
cp "$(dirname "$0")"/scripts/* "$STAGE/bin/"
# which of a release's files are for this board
sed -n 's/^set(PIMIX_IMAGE \(.*\))/\1/p' "$BOARD/board.cmake" > "$STAGE/lib/image"
while read -r program; do
    case "$program" in
    '' | '#'*) ;;
    # a board may leave some out altogether
    *) if [ -f "$STAGE/bin/$program" ]; then mv "$STAGE/bin/$program" "$STAGE-card/bin/"; fi ;;
    esac
done < "$(dirname "$0")/on-card"
# made here because CMake cannot carry a file called [ in a list of dependencies
ln -s test "$STAGE/bin/["
# programs that go by what they are called as
ln -s vi "$STAGE/bin/view"
ln -s ssh "$STAGE/bin/dropbearkey"
ln -s ssh "$STAGE/bin/dropbear"
ln -s fsck.ext2 "$STAGE/bin/fsck.ext4"
ln -s mkfs.ext2 "$STAGE/bin/mkfs.ext4"
ln -s reboot "$STAGE/bin/halt"
ln -s reboot "$STAGE/bin/poweroff"
