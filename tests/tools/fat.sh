#!/bin/sh
# Builds mkfs.fat, fsck.fat and fdisk for this machine with the sanitizers on, and checks what they
# make with the tools other systems have: fsck.fat for the file systems and sfdisk for the
# partition tables. That Pimix mounts what mkfs.fat makes is checked by tests/host/run.sh.
#
#   tests/tools/fat.sh
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
PATH=$PATH:/usr/sbin:/sbin

flags="-std=c11 -D_XOPEN_SOURCE=700 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined"
flags="$flags -fno-sanitize-recover=undefined"
for tool in mkfs.fat fsck.fat fdisk; do
    ${CC:-cc} $flags -o "$work/$tool" "$repo/user/bin/$tool.c" || exit 1
done
mkfs=$work/mkfs.fat
fdisk=$work/fdisk
img=$work/volume.img
disk=$work/disk.img
status=0

pass()
{
    echo "$1: ok"
}

# what is in the file "why" is shown under the line for the case
fail()
{
    echo "$1: FAILED"
    sed 's/^/    /' "$work/why"
    status=1
}

# made NAME SIZE KIND [OPTION...]: mkfs.fat makes a volume of that size, of that kind of FAT,
# and fsck.fat finds nothing wrong with it and counts the clusters mkfs.fat said it has.
made()
{
    name="mkfs.fat: $1"
    size=$2
    kind=$3
    shift 3
    if ! truncate -s "$size" "$img" 2> /dev/null; then
        echo "$name: left out, since a file of $size cannot be made here"
        return
    fi
    if "$mkfs" "$@" "$img" > "$work/out" 2> "$work/why" && fsck.fat -n "$img" > "$work/why" 2>&1; then
        said=$(sed -n 's/^.*: FAT\([0-9]*\), \([0-9]*\) clusters of .*$/\1 \2/p' "$work/out")
        counted=$(sed -n 's|^.*, [0-9]*/\([0-9]*\) clusters$|\1|p' "$work/why")
        # other systems go by the count alone: FAT32 has 65525 clusters or more
        real=16
        [ "${counted:-0}" -lt 65525 ] || real=32
        if [ "$said" = "$kind $counted" ] && [ $real = "$kind" ]; then
            pass "$name"
        else
            echo "wanted FAT$kind; mkfs.fat said \"$said\" and fsck.fat counted $counted clusters" > "$work/why"
            fail "$name"
        fi
    else
        fail "$name"
    fi
    rm -f "$img"
}

# refused NAME STATUS BYTES [OPTION...]: mkfs.fat ends with that status and leaves alone a
# file of that size.
refused()
{
    name="mkfs.fat: $1"
    want=$2
    size=$3
    shift 3
    head -c "$size" /dev/urandom > "$img"
    cp "$img" "$work/before"
    got=0
    "$mkfs" "$@" "$img" > "$work/why" 2>&1 || got=$?
    if [ $got = "$want" ] && cmp -s "$img" "$work/before"; then
        pass "$name"
    else
        echo "status $got, where $want was expected, or the file was changed" >> "$work/why"
        fail "$name"
    fi
    rm -f "$img"
}

# The partitions sfdisk finds on the disk, each as "number start sectors type;".
partitions()
{
    sfdisk -d "$disk" 2> /dev/null |
        sed -n 's/^.*\([1-4]\) : start= *\([0-9]*\), size= *\([0-9]*\), type=\([0-9a-f]*\).*$/\1 \2 \3 \4;/p' | tr -d '\n'
}

# table NAME EXPECTED COMMANDS [SAID]: fdisk is given the commands, in the form printf takes,
# and sfdisk then finds the partitions expected, with nothing wrong with the table; fdisk
# must also have said what is in SAID, which is a pattern for grep.
table()
{
    name="fdisk: $1"
    printf "$3" | "$fdisk" "$disk" > "$work/out" 2>&1
    found=$(partitions)
    if [ "$found" != "$2" ]; then
        { echo "sfdisk found \"$found\", where \"$2\" was expected, after fdisk said:"; cat "$work/out"; } > "$work/why"
        fail "$name"
    elif ! sfdisk -V "$disk" > "$work/why" 2>&1; then
        fail "$name"
    elif [ -n "$4" ] && ! grep -q "$4" "$work/out"; then
        { echo "fdisk did not say \"$4\", but:"; cat "$work/out"; } > "$work/why"
        fail "$name"
    else
        pass "$name"
    fi
}

empty_disk()
{
    rm -f "$disk"
    truncate -s "$1" "$disk"
}

# a table from sfdisk: a FAT partition that a PC is to start from, a gap, and a Linux one
sfdisk_disk()
{
    empty_disk 64M
    printf 'label: dos\nlabel-id: 0x1234abcd\nstart=2048, size=32768, type=c, bootable\nstart=40960, size=20480, type=83\n' |
        sfdisk -q "$disk" > /dev/null 2>&1
}

if command -v fsck.fat > /dev/null; then
    made "3 MB" 3M 16
    made "16 MB" 16M 16
    made "32 MB, the largest that is FAT16 unless asked for" 32M 16
    made "33 MB, the smallest that is FAT32" 33M 32
    made "64 MB" 64M 32
    made "300 MB" 300M 32
    made "2 GB" 2G 32
    made "8 GB" 8G 32
    made "32 GB" 32G 32
    made "64 GB" 64G 32
    made "FAT16 asked for on 64 MB" 64M 16 -F 16
    made "FAT16 asked for on 512 MB" 512M 16 -F 16
    made "FAT16 asked for on 2 GB" 2G 16 -F 16
    made "FAT16 asked for on 4 GB, with clusters of 64 KB" 4095M 16 -F 16
    made "FAT32 asked for on 40 MB" 40M 32 -F 32
    made "clusters of one sector" 64M 32 -s 1
    made "clusters of 4 KB, which leaves too few for FAT32" 64M 16 -s 8
    made "clusters of 32 KB with FAT32" 4G 32 -F 32 -s 64
    made "clusters of 16 KB with FAT16" 300M 16 -F 16 -s 32
    made "a label" 64M 32 -n 'My Card 1'
    made "a label with FAT16" 16M 16 -n pimix

    # the label is in the first sector and is the root directory's first entry, in capitals
    truncate -s 64M "$img"
    "$mkfs" -n 'My Card 1' "$img" > "$work/out" 2> "$work/why"
    first=$(dd if="$img" bs=1 skip=71 count=11 2> /dev/null)
    root=$(($(od -An -tu2 -j14 -N2 "$img") + 2 * $(od -An -tu4 -j36 -N4 "$img")))
    entry=$(dd if="$img" bs=1 skip=$((root * 512)) count=11 2> /dev/null)
    if [ "$first" = "MY CARD 1  " ] && [ "$entry" = "MY CARD 1  " ] && grep -q 'label MY CARD 1$' "$work/out"; then
        pass "mkfs.fat: where the label is kept"
    else
        echo "the first sector has \"$first\" and the root directory \"$entry\"" >> "$work/why"
        fail "mkfs.fat: where the label is kept"
    fi

    # a file that was full of something else
    tr '\0' '\377' < /dev/zero | head -c 41943040 > "$img"
    if "$mkfs" "$img" > "$work/why" 2>&1 && fsck.fat -n "$img" > "$work/why" 2>&1; then
        pass "mkfs.fat: over what was there before"
    else
        fail "mkfs.fat: over what was there before"
    fi
    rm -f "$img"

    refused "too small for any FAT" 1 1048576
    refused "too small for FAT32" 1 16777216 -F 32
    refused "too large for FAT16 with clusters of 1 KB" 1 134217728 -F 16 -s 2
    refused "too few clusters for FAT32 with clusters of 4 KB" 1 67108864 -F 32 -s 8
    refused "a cluster size that is not a power of two" 2 8388608 -s 3
    refused "a label that is too long" 2 8388608 -n 'twelve chars'
    refused "a label with a character FAT does not allow" 2 8388608 -n 'a*b'
    refused "a kind of FAT it does not make" 2 8388608 -F 12
    got=0
    "$mkfs" > "$work/why" 2>&1 || got=$?
    if [ $got = 2 ]; then pass "mkfs.fat: no device given"; else fail "mkfs.fat: no device given"; fi
    got=0
    "$mkfs" "$work/missing" > "$work/why" 2>&1 || got=$?
    if [ $got = 1 ]; then pass "mkfs.fat: a device that does not exist"; else fail "mkfs.fat: a device that does not exist"; fi
else
    echo "mkfs.fat: left out, since fsck.fat (dosfstools) is not installed"
fi

# Volumes that are damaged at random are repaired, also with room for only some of the clusters at a time. FSCK_SEEDS
# asks for other ones and FSCK_TURNS for more.
if command -v fsck.fat > /dev/null; then
    ${CC:-cc} $flags -DBITS_MOST=2048 -o "$work/fsck.fat-small" "$repo/user/bin/fsck.fat.c" || exit 1
    checks=
    for seed in ${FSCK_SEEDS:-1 2}; do
        for which in fsck.fat fsck.fat-small; do
            mkdir "$work/$which.$seed"
            python3 "$here/fsck_fat.py" "$work/$which" "$work/$which.$seed" $seed ${FSCK_TURNS:-25} > "$work/$which.$seed/said" 2>&1 &
            checks="$checks $!:$which.$seed"
        done
    done
    for check in $checks; do
        if wait "${check%%:*}"; then
            pass "${check#*:}: what it repairs"
        else
            cat "$work/${check#*:}/said" > "$work/why"
            fail "${check#*:}: what it repairs"
        fi
    done
fi

if command -v sfdisk > /dev/null; then
    empty_disk 64M
    table "one partition, with every default" "1 2048 129024 83;" 'n\n\n\n\nw\n' "has no partition table"

    empty_disk 64M
    table "a FAT partition and a Linux one" "1 2048 32768 c;2 34816 96256 83;" 'n\n1\n\n+16M\nt\nc\nn\n2\n\n\np\nw\n' \
        "^${disk}1  *2048  *34815  *32768  *16M  *c W95 FAT32 (LBA)$"

    empty_disk 3G
    table "sizes in sectors, K, M and G" "1 2048 2097152 83;2 2099200 1024000 83;3 3123200 100 82;4 4000000 1000000 83;" \
        'n\n1\n2048\n+1G\nn\n2\n\n+512000K\nn\n3\n\n+100\nn\n4\n4000000\n4999999\nt\n3\n82\nw\n'

    empty_disk 64M
    table "four partitions, and no fifth" "1 2048 2048 83;2 4096 2048 83;3 6144 2048 83;4 8192 2048 83;" \
        'n\n\n\n+1M\nn\n\n\n+1M\nn\n\n\n+1M\nn\n\n\n+1M\nn\nw\n' "All four partitions are in use"

    empty_disk 64M
    table "a partition out of order, and the gaps around it" "1 2048 63488 83;2 65536 8192 83;3 73728 57344 83;" \
        'n\n2\n65536\n+4M\nn\n1\n\n\nn\n3\n\n\nw\n'

    empty_disk 64M
    table "a first sector inside a partition" "1 2048 32768 83;" 'n\n1\n2048\n+16M\nn\n2\n4096\nw\n' "inside a partition"
    empty_disk 64M
    table "a last sector past the end" "1 2048 32768 83;" 'n\n1\n2048\n+16M\nn\n2\n40000\n999999\nw\n' "does not fit"
    empty_disk 64M
    table "a size past the end" "1 2048 32768 83;" 'n\n1\n2048\n+16M\nn\n2\n40000\n+1G\nw\n' "does not fit"
    empty_disk 64M
    table "a size with a unit it does not know" "1 2048 32768 83;" 'n\n1\n2048\n+16M\nn\n2\n40000\n+1T\nw\n' "neither a sector nor a size"
    empty_disk 64M
    table "a number that is in use" "1 2048 32768 83;" 'n\n1\n2048\n+16M\nn\n1\nw\n' "Partition 1 is in use"
    empty_disk 64M
    table "a number that no partition has" "1 2048 32768 83;" 'n\n1\n2048\n+16M\nn\n5\nx\nw\n' "not a partition's number"
    empty_disk 64M
    table "a type that is not one" "1 2048 32768 83;" 'n\n1\n2048\n+16M\nt\n9z\nt\n0\nw\n' "not a code"
    empty_disk 64M
    table "the first sector, which the table is in" "" 'n\n1\n0\nw\n' "not a sector the device has after its first"

    empty_disk 1M
    table "a device too small for the usual start" "1 1 2047 83;" 'n\n\n\n\nw\n'

    sfdisk_disk
    printf 'code a PC starts with' | dd of="$disk" bs=1 seek=24 conv=notrunc 2> /dev/null
    cp "$disk" "$work/before"
    table "changes to a table from sfdisk" "1 2048 32768 c;2 34816 96256 7;" 'd\n2\nn\n2\n\n\nt\n2\n7\nw\n'
    if cmp -s -n 440 "$disk" "$work/before" && sfdisk -d "$disk" | grep -q 'label-id: 0x1234abcd' &&
        sfdisk -d "$disk" | grep -q '1 : .*bootable'; then
        pass "fdisk: what it was not asked to change stays"
    else
        sfdisk -d "$disk" > "$work/why" 2>&1
        fail "fdisk: what it was not asked to change stays"
    fi

    sfdisk_disk
    "$fdisk" -l "$disk" > "$work/out" 2>&1
    listed=$(awk -v d="$disk" 'index($0, d) == 1 && $2 == "*" { $2 = "" } index($0, d) == 1 { $0 = $0; printf "%s %s %s %s;", substr($1, length(d) + 1), $2, $4, $6 }' "$work/out")
    if [ "$listed" = "$(partitions)" ] && grep -q '^Disk identifier: 0x1234abcd$' "$work/out" &&
        grep -q "^Disk $disk: 64 MiB, 67108864 bytes, 131072 sectors$" "$work/out" && grep -q "^${disk}1  *\*  *2048 " "$work/out"; then
        pass "fdisk: -l lists a table from sfdisk"
    else
        cp "$work/out" "$work/why"
        fail "fdisk: -l lists a table from sfdisk"
    fi

    sfdisk_disk
    table "o starts with nothing" "1 2048 129024 83;" 'o\nn\n\n\n\nw\n'
    if sfdisk -d "$disk" | grep -q 'label-id: 0x1234abcd'; then
        echo "the new table has the old one's identifier" > "$work/why"
        fail "fdisk: a new table has an identifier of its own"
    else
        pass "fdisk: a new table has an identifier of its own"
    fi

    sfdisk_disk
    cp "$disk" "$work/before"
    got=0
    printf 'd\n1\nn\n\n\n\nq\n' | "$fdisk" "$disk" > "$work/why" 2>&1 || got=$?
    if [ $got = 0 ] && cmp -s "$disk" "$work/before"; then pass "fdisk: q writes nothing"; else fail "fdisk: q writes nothing"; fi
    got=0
    printf 'd\n1\nn\n\n\n' | "$fdisk" "$disk" > "$work/why" 2>&1 || got=$?
    if [ $got = 1 ] && cmp -s "$disk" "$work/before" && grep -q "Nothing has been written" "$work/why"; then
        pass "fdisk: commands that end before w write nothing"
    else
        fail "fdisk: commands that end before w write nothing"
    fi

    empty_disk 64M
    "$mkfs" "$disk" > /dev/null 2>&1
    "$fdisk" -l "$disk" > "$work/why" 2>&1
    if grep -q "A FAT file system, and no partition table" "$work/why"; then
        pass "fdisk: -l on a file system with no table"
    else
        fail "fdisk: -l on a file system with no table"
    fi
    table "a table in place of a file system" "1 2048 129024 83;" 'n\n\n\n\nw\n' "has a FAT file system and no partition table"

    if truncate -s 3T "$work/large.img" 2> /dev/null; then
        saved=$disk
        disk=$work/large.img
        table "a device past 2 TB, the last sector a table can give" "1 2048 4294965247 83;" 'n\n\n\n\nw\n'
        rm -f "$disk"
        disk=$saved
    else
        echo "fdisk: a device past 2 TB: left out, since a file of 3T cannot be made here"
    fi

    got=0
    "$fdisk" > "$work/why" 2>&1 || got=$?
    if [ $got = 2 ]; then pass "fdisk: no device given"; else fail "fdisk: no device given"; fi
    got=0
    "$fdisk" -l "$work/missing" > "$work/why" 2>&1 || got=$?
    if [ $got = 1 ]; then pass "fdisk: a device that does not exist"; else fail "fdisk: a device that does not exist"; fi
else
    echo "fdisk: left out, since sfdisk (util-linux) is not installed"
fi
exit $status
