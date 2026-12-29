#!/bin/sh
# Makes an SD card for Pimix, or brings one up to date.
#
#   sudo tools/make-card.sh [-b BOARD] [-t TYPE] DEVICE
#   sudo tools/make-card.sh [-b BOARD] --update DEVICE
#
# DEVICE is the whole card, such as /dev/sdb. It gets an MBR partition table with two partitions: a
# FAT32 one with Pimix's UF2 in pico2-apps, and at the end 512 MB of TYPE with the compiler, the
# manual pages, /etc and /root. Everything on the card is lost but the boot loader's BOOT2350.* and
# BOOT2040.* files.
#
# TYPE is ext4 unless given, or ext2. Pimix on the Pico Plus 2 W writes ext4 through its journal, so that
# the card need not be checked after a loss of power. Pimix up to v0.2.0 can only use ext2.
#
# With --update only the UF2 and what Pimix has put in /usr are replaced. Pimix itself brings /etc up
# to date when it next starts.
#
# BOARD is plus2w unless given, or pico2w. "./build.sh card" has to have been run for it first, not
# as root.
set -e
umask 022

PATH=$PATH:/usr/sbin:/sbin
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SECTOR=512
MB=$((1048576 / SECTOR))
# the largest file system that the Pico 2 W has the memory to check when it starts
EXT2_MB=512
SMALLEST_MB=600
# what a partition table of this kind can describe
LARGEST_MB=2097152
# the list of what this script has put in /usr, for a later --update to know what may be removed
LIST=var/lib/pimix/files

board=plus2w
type=
update=
device=
work=
saved=
erased=

say() {
    echo "make-card: $1" >&2
}

fail() {
    say "$1"
    exit 1
}

usage() {
    echo "usage: sudo $0 [-b plus2w|pico2w] [-t ext4|ext2 | --update] DEVICE" >&2
    exit 2
}

finish() {
    status=$?
    trap - EXIT
    [ -n "$work" ] || exit $status
    umount "$work/fat" 2> /dev/null || true
    umount "$work/system" 2> /dev/null || true
    # rmdir takes only what is empty, so a file system that could not be unmounted is not touched
    rmdir "$work/fat" "$work/system" 2> /dev/null || true
    if [ $status -ne 0 ] && [ -n "$erased" ] && [ -n "$saved" ]; then
        say "the card is not finished; its boot loader files are in $work/saved"
    else
        rm -rf "$work/saved" "$work/files"
        rmdir "$work" 2> /dev/null || true
    fi
    exit $status
}

while [ $# -gt 0 ]; do
    case "$1" in
    -b) [ $# -gt 1 ] || usage; board=$2; shift ;;
    -t) [ $# -gt 1 ] || usage; type=$2; shift ;;
    --update) update=1 ;;
    -*) usage ;;
    *) [ -z "$device" ] || usage; device=$1 ;;
    esac
    shift
done
[ -n "$device" ] || usage
# a card that is brought up to date keeps the type it has
[ -z "$type" ] || [ -z "$update" ] || usage
case "$type" in
'') type=ext4 ;;
ext2 | ext4) ;;
*) usage ;;
esac

case "$board" in
plus2w) BUILD=$ROOT/build; UF2=pimix-pim2w.uf2 ;;
pico2w) BUILD=$ROOT/build-pico2w; UF2=pimix-pico2w.uf2 ;;
*) usage ;;
esac
TREE=$BUILD/card/mnt/sd
FAT=$BUILD/card/mnt/fat
STAGE=$BUILD/user/stage
if [ ! -f "$FAT/pico2-apps/$UF2" ] || [ ! -d "$TREE/usr/bin" ] || [ ! -d "$STAGE/etc" ]; then
    fail "$BUILD is not complete; run ./build.sh card first (PIMIX_BOARD=pico2w ./build.sh card for the Pico 2 W)"
fi

for tool in lsblk blkid sfdisk mkfs.fat mke2fs e2fsck blockdev; do
    command -v $tool > /dev/null || fail "$tool is not installed"
done
[ -b "$device" ] || fail "$device is not a disk"
device=$(readlink -f "$device")
short=${device#/dev/}
kind=$(lsblk -dnro TYPE "$device")
case "$kind" in
disk | loop) ;;
part) fail "$device is one partition; give the whole card, which is /dev/$(lsblk -dnro PKNAME "$device")" ;;
*) fail "$device is not a card ($kind)" ;;
esac
# the kernel makes no devices for the partitions of an image file that was attached without -P
if [ "$kind" = loop ] && [ "$(cat "/sys/block/$short/loop/partscan")" = 0 ]; then
    fail "$device was attached without its partitions; run losetup -d $device, then losetup -fP --show IMAGE"
fi

# Anything in use for more than files that a desktop has opened is part of a running system.
for part in $(lsblk -nro TYPE "$device"); do
    case "$part" in
    disk | loop | part) ;;
    *) fail "$device is in use by the system ($part)" ;;
    esac
done
mounted() {
    # one line for each place, with a space in it as \040
    awk -v d="$device" 'index($1, d) == 1 && substr($1, length(d) + 1) ~ /^p?[0-9]*$/ { print $2 }' /proc/mounts
}
for place in $(mounted); do
    case "$place" in
    /media/* | /run/media/* | /mnt | /mnt/*) ;;
    *) fail "$device is in use by the system: it is mounted at $place" ;;
    esac
done

[ "$(id -u)" = 0 ] || fail "only root can write to $device; run it with sudo"
for part in $(lsblk -nrpo NAME "$device"); do
    found=$(blkid -o value -s TYPE "$part" || true)
    case "$found" in
    LVM2_member | linux_raid_member | zfs_member | crypto_LUKS | swap)
        fail "$part is part of a system ($found)" ;;
    esac
done
[ "$(blockdev --getro "$device")" = 0 ] || fail "$device cannot be written; is the card's lock switch on?"
sectors=$(($(blockdev --getsize64 "$device") / SECTOR))
[ $((sectors / MB)) -ge $SMALLEST_MB ] || fail "$device is too small: $((sectors / MB)) MB, and $SMALLEST_MB MB are needed"
[ $((sectors / MB)) -le $LARGEST_MB ] || fail "$device is larger than the 2 TB that a card for Pimix can be"

case "$device" in
*[0-9]) first=${device}p1; second=${device}p2 ;;
*) first=${device}1; second=${device}2 ;;
esac
if [ -n "$update" ]; then
    if [ ! -b "$first" ] || [ ! -b "$second" ]; then
        fail "$device does not have the two partitions of a card for Pimix"
    fi
    [ "$(blkid -o value -s TYPE "$first")" = vfat ] || fail "$first is not a FAT file system"
    type=$(blkid -o value -s TYPE "$second" || true)
    case "$type" in
    ext2 | ext4) ;;
    *) fail "$second is not an ext2 or ext4 file system" ;;
    esac
fi

echo
lsblk -o NAME,SIZE,FSTYPE,LABEL,MOUNTPOINT,TRAN,MODEL "$device"
echo
if [ "$(lsblk -dnro RM "$device")" = 0 ] && [ "$(lsblk -dnro TRAN "$device")" != usb ]; then
    echo "Note: $device does not say that it is removable. Is it the SD card?"
fi
if [ -n "$update" ]; then
    echo "Pimix's files on $device will be replaced by those in $BUILD."
else
    echo "EVERYTHING on $device will be erased, except the boot loader's files (BOOT2350.*)."
fi
printf 'Type %s to go on: ' "$short"
read -r answer || answer=
[ "$answer" = "$short" ] || fail "nothing was changed"

trap finish EXIT
trap 'exit 1' HUP INT TERM
work=$(mktemp -d)
mkdir "$work/fat" "$work/system" "$work/saved"

unmount_all() {
    for place in $(mounted); do
        umount "$(printf '%b' "$place")"
    done
}

put_uf2() {
    mkdir -p "$work/fat/pico2-apps"
    # by way of another file, so that a card taken out too soon keeps the UF2 it had
    cp "$FAT/pico2-apps/$UF2" "$work/fat/pico2-apps/$UF2.part"
    sync -f "$work/fat"
    mv -f "$work/fat/pico2-apps/$UF2.part" "$work/fat/pico2-apps/$UF2"
}

# Copies build/card/mnt/sd/usr, whose files belong to whoever built them, as root's.
put_usr() {
    (cd "$TREE" && find usr ! -type d | sort) > "$work/files"
    if [ -f "$work/system/$LIST" ]; then
        # what an earlier Pimix put there and this one no longer has
        sort "$work/system/$LIST" | comm -23 - "$work/files" | while read -r old; do
            case "$old" in
            *..* | /*) ;;
            usr/*) rm -f "$work/system/$old" ;;
            esac
        done
    fi
    (cd "$TREE" && find usr -type d) | while read -r directory; do
        [ -d "$work/system/$directory" ] || mkdir "$work/system/$directory"
        chown 0:0 "$work/system/$directory"
        chmod 755 "$work/system/$directory"
    done
    while read -r file; do
        rm -f "$work/system/$file"
        cp -P "$TREE/$file" "$work/system/$file"
        chown -h 0:0 "$work/system/$file"
        if [ -L "$work/system/$file" ]; then
            continue
        elif [ -x "$TREE/$file" ]; then
            chmod 755 "$work/system/$file"
        else
            chmod 644 "$work/system/$file"
        fi
    done < "$work/files"
    mkdir -p "$work/system/var/lib/pimix"
    cp "$work/files" "$work/system/$LIST"
    chmod 644 "$work/system/$LIST"
}

put_system() {
    for directory in home var var/lib var/lib/pimix var/log; do
        mkdir -m 755 "$work/system/$directory"
    done
    mkdir -m 700 "$work/system/root"
    cp -r "$STAGE/etc" "$work/system/etc"
    # what cardsetup compares with a later firmware's, to tell its changes from the user's
    cp -r "$STAGE/etc" "$work/system/var/lib/pimix/etc"
    chown -R 0:0 "$work/system/etc" "$work/system/var"
    chmod -R u=rwX,go=rX "$work/system/etc" "$work/system/var"
    chmod 600 "$work/system/etc/shadow" "$work/system/var/lib/pimix/etc/shadow"
    chmod 700 "$work/system/var/lib/pimix/etc"
    printf 'format=1\ncreated=%s\netc=card\nroot=card\n' "$(date +%F)" > "$work/system/.pimix"
    chmod 644 "$work/system/.pimix"
}

unmount_all
if [ -n "$update" ]; then
    # 1 is for errors that it has put right
    e2fsck -p "$second" || [ $? -eq 1 ] || fail "$second has errors; run e2fsck on it first"
    mount -t vfat "$first" "$work/fat"
    mount -t "$type" "$second" "$work/system"
    if [ ! -f "$work/system/.pimix" ] && [ ! -e "$work/system/etc/ttys" ] && [ ! -d "$work/system/usr/lib/tcc" ]; then
        fail "$device is not a card for Pimix; nothing was changed"
    fi
else
    # some cards have a file system on the whole of them, and no partitions
    old=$first
    [ -b "$old" ] || old=$device
    if [ "$(blkid -o value -s TYPE "$old")" = vfat ]; then
        mount -t vfat -o ro "$old" "$work/fat" ||
            fail "the boot loader's files cannot be read from $old; to go on without them: sudo wipefs -a $device"
        for file in "$work/fat"/[Bb][Oo][Oo][Tt]2350.* "$work/fat"/[Bb][Oo][Oo][Tt]2040.*; do
            [ -f "$file" ] || continue
            cp "$file" "$work/saved/"
            saved="$saved $(basename "$file")"
        done
        umount "$work/fat"
    fi
    echo "Making the partitions..."
    erased=1
    # partitions start at whole megabytes, which is what cards are fastest with
    second_start=$(((sectors / MB - EXT2_MB) * MB))
    sfdisk -q --wipe always --wipe-partitions always "$device" > /dev/null << TABLE
label: dos
start=$MB, size=$((second_start - MB)), type=c
start=$second_start, size=$((EXT2_MB * MB)), type=83
TABLE
    blockdev --rereadpt "$device" 2> /dev/null || true
    tries=0
    while [ ! -b "$first" ] || [ ! -b "$second" ]; do
        tries=$((tries + 1))
        [ $tries -le 50 ] || fail "$first and $second did not appear"
        sleep 0.2
    done
    if command -v udevadm > /dev/null; then
        udevadm settle || true
    fi
    # a desktop may have opened what it took for old file systems
    unmount_all
    mkfs.fat -F 32 -n PIMIX "$first" > /dev/null
    mke2fs -q -F -t "$type" -L pimix "$second"
    unmount_all
    mount -t vfat "$first" "$work/fat"
    mount -t "$type" "$second" "$work/system"
    for file in "$work/saved"/*; do
        if [ -f "$file" ]; then cp "$file" "$work/fat/"; fi
    done
    put_system
fi
echo "Copying the files..."
put_uf2
put_usr
echo "Writing them to the card..."
umount "$work/fat"
umount "$work/system"
unmount_all
sync

if [ -n "$update" ]; then
    echo "$device is up to date with $BUILD, and can be taken out."
else
    echo "$device is ready for Pimix, and can be taken out."
    if [ -n "$saved" ]; then
        echo "Put back:$saved"
    else
        echo "It had no boot loader (BOOT2350.uf2). To start Pimix from the card, copy the uf2loader's to it."
    fi
fi
