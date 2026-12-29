#!/bin/sh
# What tools/make-card.sh refuses, all of which it does before it writes anything, and the list of
# programs that go on the card. Making a card needs root and a card.
#
#   tests/tools/make-card.sh
set -u

repo=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
failed=0

check() {
    if [ "$2" = "$3" ]; then
        echo "ok   $1"
    else
        printf 'FAIL %s\n  wanted: %s\n  got:    %s\n' "$1" "$3" "$2"
        failed=1
    fi
}

# a copy with a build directory beside it, so that nothing depends on what has been built here
mkdir -p "$work/tools" "$work/build/card/mnt/sd/usr/bin" "$work/build/card/mnt/fat/pico2-apps" "$work/build/user/stage/etc"
cp "$repo/tools/make-card.sh" "$work/tools/"
said() {
    "$work/tools/make-card.sh" "$@" < /dev/null 2>&1 | tail -n 1
}

check "no device" "$(said | cut -c1-11)" "usage: sudo"
check "two devices" "$(said /dev/one /dev/two | cut -c1-11)" "usage: sudo"
check "an unknown board" "$(said -b pico9 /dev/one | cut -c1-11)" "usage: sudo"
check "an unknown type" "$(said -t fat32 /dev/one | cut -c1-11)" "usage: sudo"
check "another type for a card that has one" "$(said -t ext4 --update /dev/one | cut -c1-11)" "usage: sudo"
check "nothing built" "$(said /dev/one)" "make-card: $work/build is not complete; run ./build.sh card first (PIMIX_BOARD=pico2w ./build.sh card for the Pico 2 W)"
touch "$work/build/card/mnt/fat/pico2-apps/pimix-pim2w.uf2"
check "no such device" "$(said /dev/nothing)" "make-card: /dev/nothing is not a disk"
touch "$work/file"
check "a file" "$(said "$work/file")" "make-card: $work/file is not a disk"
check "another device" "$(said /dev/null)" "make-card: /dev/null is not a disk"
check "ext2" "$(said -t ext2 /dev/null)" "make-card: /dev/null is not a disk"
check "ext4" "$(said -t ext4 /dev/null)" "make-card: /dev/null is not a disk"
if [ "$(id -u)" != 0 ]; then
    for disk in $(lsblk -dnro NAME,TYPE | awk '$2 == "disk" { print $1 }'); do
        case "$(said "/dev/$disk")" in
        *"in use by the system"* | *"only root"*) answer=refused ;;
        *) answer="not refused" ;;
        esac
        check "the disk $disk" "$answer" refused
    done
fi

programs=$(sed '/^#/d; /^$/d' "$repo/user/on-card")
check "no program is listed twice" "$(echo "$programs" | sort | uniq -d)" ""
# a program that the firmware's scripts run has to be in the firmware
used=
for program in $programs; do
    if grep -hv '^ *#' "$repo"/user/root/etc/rc "$repo"/user/root/etc/profile "$repo"/user/root/etc/rc.network |
        grep -v '^ *echo ' | grep -qE "(^|[;&|(] *)$program( |\$)"; then
        used="$used $program"
    fi
done
check "none is needed to start" "$used" ""

exit $failed
