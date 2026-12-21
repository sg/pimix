#!/bin/sh
# Builds mkfs.ext2 and fsck.ext2 as programs for this machine, with the address and
# undefined-behaviour sanitizers on, and tries them against e2fsprogs: e2fsck must find
# nothing wrong with what mkfs.ext2 makes, nor with what fsck.ext2 has repaired.
#
#   tests/tools/ext2.sh
#
# EXT2_SEEDS=20 tries that many power cuts at each of two moments on each kind of image
# instead of 6.
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
PATH=$PATH:/usr/sbin:/sbin

for tool in mke2fs e2fsck debugfs dumpe2fs; do
    command -v $tool > /dev/null || { echo "ext2.sh: $tool (of e2fsprogs) is needed"; exit 1; }
done

flags="-std=c11 -D_XOPEN_SOURCE=700 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined"
flags="$flags -fno-sanitize-recover=undefined"
${CC:-cc} $flags -o "$work/mkfs.ext2" "$repo/user/bin/mkfs.ext2.c" || exit 1
${CC:-cc} $flags -o "$work/fsck.ext2" "$repo/user/bin/fsck.ext2.c" || exit 1
mkfs="$work/mkfs.ext2"
fsck="$work/fsck.ext2"
# a fault the sanitizers find must not pass for one of fsck's own exit statuses
export ASAN_OPTIONS=exitcode=99 UBSAN_OPTIONS=exitcode=98
status=0
cd "$work" || exit 1

pass()
{
    echo "$1: ok"
}

# the reason is shown under the line for the case
fail()
{
    echo "$1: FAILED"
    echo "    $2"
    status=1
}

# Whether e2fsck has nothing at all to say against an image.
clean() {
    e2fsck -fn "$1" > e2fsck.out 2>&1 && ! grep -q '?' e2fsck.out
}

complaint() {
    grep -m 2 -B 1 '?' e2fsck.out | tr '\n' ' '
}

field() {
    dumpe2fs -h "$1" 2> /dev/null | sed -n "s/^$2:[[:space:]]*//p"
}

inode_of() {
    debugfs -R "stat $2" "$1" 2> /dev/null | sed -n 's/^Inode: \([0-9]*\).*/\1/p'
}

# poke IMAGE OFFSET BYTE...: writes bytes, given in decimal, into an image.
poke() {
    poke_image=$1
    poke_at=$2
    shift 2
    for byte; do
        printf "\\$(printf %03o "$byte")" | dd of="$poke_image" bs=1 seek="$poke_at" conv=notrunc 2> /dev/null
        poke_at=$((poke_at + 1))
    done
}

# An image's contents apart from its superblock, which every run with -y writes the time into.
body() {
    { head -c 1024 "$1"; tail -c +2049 "$1"; } | cksum
}

# --- mkfs.ext2 ---

# mkfs_case NAME SIZE BLOCK_SIZE [OPTIONS...]
mkfs_case() {
    name="mkfs $1"
    size=$2
    block_size=$3
    shift 3
    rm -f mkfs.img
    truncate -s "$size" mkfs.img
    # what a card held before must not be taken for part of the new file system
    printf 'U\252' | dd of=mkfs.img bs=1 seek=510 conv=notrunc 2> /dev/null
    if ! "$mkfs" -q "$@" mkfs.img > out 2>&1; then
        fail "$name" "mkfs.ext2 failed: $(tail -n 2 out)"
        return
    fi
    clean mkfs.img || { fail "$name" "e2fsck: $(complaint)"; return; }
    [ "$(field mkfs.img 'Block size')" = "$block_size" ] || { fail "$name" "the block size is $(field mkfs.img 'Block size')"; return; }
    [ "$(field mkfs.img 'Inode size')" = 128 ] || { fail "$name" "the inode size is not 128"; return; }
    [ "$(field mkfs.img 'Filesystem features')" = "filetype sparse_super large_file" ] ||
        { fail "$name" "the features are $(field mkfs.img 'Filesystem features')"; return; }
    [ "$(field mkfs.img 'Filesystem state')" = clean ] || { fail "$name" "it is not marked clean"; return; }
    [ "$(field mkfs.img 'Filesystem revision #')" = "1 (dynamic)" ] || { fail "$name" "it is not revision 1"; return; }
    blocks=$(field mkfs.img 'Block count')
    bytes=$(stat -c %s mkfs.img)
    # no more than a part of one group may go unused at the end
    [ $((blocks * block_size)) -le "$bytes" ] && [ $((blocks * block_size + 8 * block_size * block_size)) -gt "$bytes" ] ||
        { fail "$name" "$blocks blocks do not fit a device of $bytes bytes"; return; }
    [ "$(od -An -tx1 -j510 -N2 mkfs.img | tr -d ' ')" = 0000 ] || { fail "$name" "the old boot sector is still there"; return; }
    pass "$name"
}

mkfs_case "1 MB" 1M 1024
mkfs_case "1 MB, 2048-byte blocks" 1M 2048 -b 2048
mkfs_case "1 MB, 4096-byte blocks" 1M 4096 -b 4096
mkfs_case "3 MB" 3M 1024
mkfs_case "23 MB" 23M 1024
mkfs_case "23 MB, 2048-byte blocks" 23M 2048 -b 2048
mkfs_case "23 MB, 4096-byte blocks" 23M 4096 -b 4096
mkfs_case "100 MB" 100M 1024
mkfs_case "100 MB, 2048-byte blocks" 100M 2048 -b 2048
mkfs_case "100 MB, 4096-byte blocks, an inode for every 64 KB" 100M 4096 -b 4096 -i 65536
mkfs_case "a last group too short to keep (8200 KB)" 8200K 1024
mkfs_case "600 MB" 600M 4096
mkfs_case "600 MB, 1024-byte blocks" 600M 1024 -b 1024
mkfs_case "600 MB, 2048-byte blocks" 600M 2048 -b 2048
mkfs_case "2 GB" 2G 4096
mkfs_case "2 GB, 1024-byte blocks" 2G 1024 -b 1024
mkfs_case "2 GB, 2048-byte blocks, an inode for every 4 KB" 2G 2048 -b 2048 -i 4096
mkfs_case "40 GB" 40G 4096

name="mkfs a label, and a size in kilobytes"
truncate -s 23M mkfs.img
if "$mkfs" -q -L pimix mkfs.img 5000 > out 2>&1 && clean mkfs.img && [ "$(field mkfs.img 'Filesystem volume name')" = pimix ] &&
    [ "$(field mkfs.img 'Block count')" = 5000 ]; then
    pass "$name"
else
    fail "$name" "$(tail -n 1 out) $(complaint)"
fi

name="mkfs a size in blocks"
if "$mkfs" -q -b 4096 mkfs.img 3000 > out 2>&1 && clean mkfs.img && [ "$(field mkfs.img 'Block count')" = 3000 ]; then
    pass "$name"
else
    fail "$name" "$(tail -n 1 out) $(complaint)"
fi

name="mkfs a new UUID each time"
first=$(field mkfs.img 'Filesystem UUID')
"$mkfs" -q mkfs.img > out 2>&1
[ -n "$first" ] && [ "$first" != "$(field mkfs.img 'Filesystem UUID')" ] && pass "$name" || fail "$name" "$first twice"

name="mkfs refuses a device too small, and one larger than it is"
truncate -s 40K small.img
if "$mkfs" -q small.img > out 2>&1 || "$mkfs" -q mkfs.img 999999 >> out 2>&1; then
    fail "$name" "it went ahead"
else
    pass "$name"
fi

# --- fsck.ext2 ---

# the same noise every time, so that a failure can be had again
noise() {
    LC_ALL=C awk -v seed="$1" -v count="$2" 'BEGIN { srand(seed); for (i = 0; i < count; i++) printf "%c", int(rand() * 256) }'
}
noise 1 300000 > big.bin
noise 2 40000 > mid.bin
noise 3 5000 > small.bin
noise 4 100 > tiny.bin
noise 5 600 > attr.bin
: > empty.bin
[ "$(stat -c %s big.bin)" = 300000 ] || { echo "ext2.sh: this awk does not write bytes as they are"; exit 1; }

# a directory of several blocks
{
    echo "mkdir many"
    i=100
    while [ $i -lt 250 ]; do
        echo "write tiny.bin many/a-file-with-quite-a-long-name-$i"
        i=$((i + 1))
    done
} > populate.many

# files and directories of every kind
cat > populate << 'END'
mkdir a
mkdir a/b
mkdir a/b/c
mkdir d
write small.bin small
write big.bin a/big
write small.bin a/b/s1
write small.bin a/b/c/s2
write big.bin d/big2
write empty.bin d/empty
symlink a/link /a/big
symlink d/longlink /a/b/c/a-name-that-is-too-long-to-be-kept-in-the-inode-and-so-is-given-a-block-of-its-own
cd d
mknod fifo p
mknod chr c 4 5
cd /
ln small a/hard
sif small links_count 2
END

# what a system at work would have been writing when the power went
cat > activity << 'END'
write mid.bin new1
mkdir e
write small.bin e/f1
write mid.bin e/f2
mkdir e/g
write small.bin e/g/f3
rm a/big
rm d/big2
rm a/b/c/s2
rmdir a/b/c
write small.bin a/b/s3
symlink e/l /e/f1
ln e/f1 e/h
sif e/f1 links_count 2
rm many/a-file-with-quite-a-long-name-101
rm many/a-file-with-quite-a-long-name-150
rm many/a-file-with-quite-a-long-name-249
write mid.bin many/another
unlink small
sif a/hard links_count 1
END

# and what it would have gone on to
{
    cat << 'END'
rm e/f2
rm e/g/f3
rmdir e/g
write big.bin e/big
mkdir d/sub
mkdir d/sub/deep
write small.bin d/sub/deep/x
rm new1
rm d/empty
rm a/link
symlink d/sub/link /d/sub/deep/a-name-that-is-too-long-to-be-kept-in-the-inode-and-so-is-given-a-block-of-its-own
END
    i=300
    while [ $i -lt 360 ]; do
        echo "write tiny.bin many/a-later-file-with-a-long-name-$i"
        i=$((i + 1))
    done
} > activity2

# base KIND: makes the image all the cases of one kind start from, as KIND.img.
base() {
    kind=$1
    rm -f "$kind.img"
    case $kind in
    own1k) truncate -s 40M "$kind.img" && "$mkfs" -q "$kind.img" ;;
    own2k) truncate -s 40M "$kind.img" && "$mkfs" -q -b 2048 "$kind.img" ;;
    own4k) truncate -s 160M "$kind.img" && "$mkfs" -q -b 4096 "$kind.img" ;;
    host1k) truncate -s 40M "$kind.img" && mke2fs -q -F -t ext2 -b 1024 "$kind.img" ;;
    host2k) truncate -s 40M "$kind.img" && mke2fs -q -F -t ext2 -b 2048 "$kind.img" ;;
    host4k) truncate -s 160M "$kind.img" && mke2fs -q -F -t ext2 -b 4096 "$kind.img" ;;
    esac > out 2>&1 || return 1
    debugfs -w -f populate.many "$kind.img" > /dev/null 2>&1
    # e2fsck -D gives the directory of several blocks the index Linux would have given it
    case $kind in host*) e2fsck -fyD "$kind.img" > /dev/null 2>&1 ;; esac
    debugfs -w -f populate "$kind.img" > /dev/null 2>&1
    # an attribute too large for the inode gets a block
    case $kind in host*) debugfs -w -R "ea_set -f attr.bin /small user.note" "$kind.img" > /dev/null 2>&1 ;; esac
    clean "$kind.img"
}

# check_repair NAME IMAGE [PATH=FILE...]: fsck.ext2 must see the damage in an image and change
# nothing with -n, repair it with -y so that neither e2fsck nor a second run of its own finds
# anything, and leave each PATH with the contents of FILE.
check_repair() {
    name=$1
    image=$2
    survivors=$3
    if clean "$image"; then
        fail "$name" "e2fsck does not see the damage"
        return
    fi
    cp --sparse=always "$image" before.img
    "$fsck" -fn "$image" > out 2>&1
    rc=$?
    [ $rc = 4 ] || { fail "$name" "-n gave exit status $rc and not 4: $(tail -n 2 out | tr '\n' ' ')"; return; }
    cmp -s "$image" before.img || { fail "$name" "-n changed the image"; return; }
    "$fsck" -fy "$image" > out 2>&1
    rc=$?
    [ $rc = 1 ] || { fail "$name" "-y gave exit status $rc and not 1: $(tail -n 2 out | tr '\n' ' ')"; return; }
    clean "$image" || { fail "$name" "e2fsck after the repair: $(complaint)"; return; }
    "$fsck" -fn "$image" > out 2>&1 || { fail "$name" "a second run finds: $(head -n 2 out | tr '\n' ' ')"; return; }
    for pair in $survivors; do
        debugfs -R "cat ${pair%%=*}" "$image" 2> /dev/null | cmp -s - "${pair#*=}" ||
            { fail "$name" "${pair%%=*} did not come through"; return; }
    done
    pass "$name"
}

# damage KIND NAME COMMANDS [PATH=FILE...]: breaks a copy of an image with debugfs.
damage() {
    cp --sparse=always "$1.img" case.img
    printf '%s\n' "$3" | debugfs -w -f - case.img > /dev/null 2>&1
    check_repair "$1: $2" case.img "$4"
}

# smash KIND NAME [PATH=FILE...]: for damage already done to case.img by other means.
smash() {
    check_repair "$1: $2" case.img "$3"
}

fresh() {
    cp --sparse=always "$1.img" case.img
}

# rollback KIND BEFORE AFTER SEED: a power cut leaves some of the sectors that were being
# written as they were; here each sector that differs between two images is given the older
# contents with a chance that goes with the seed.
rollback() {
    name="$1: power cut $4"
    cp --sparse=always "$3" case.img
    awk -v seed="$4" 'BEGIN { srand(seed); chance = (seed % 5 + 1) / 6 } rand() < chance' sectors > chosen
    while read -r sector; do
        dd if="$2" of=case.img bs=512 skip="$sector" seek="$sector" count=1 conv=notrunc 2> /dev/null
    done < chosen
    # a file system that was mounted for writing says so in its superblock
    debugfs -w -R "ssv state 0" case.img > /dev/null 2>&1
    "$fsck" -p case.img > out 2>&1
    rc=$?
    [ $rc -le 1 ] || { fail "$name" "-p gave exit status $rc: $(tail -n 2 out | tr '\n' ' ')"; return; }
    clean case.img || { fail "$name" "e2fsck after the repair: $(complaint)"; return; }
    "$fsck" -fn case.img > out 2>&1 || { fail "$name" "a second run finds: $(head -n 2 out | tr '\n' ' ')"; return; }
    pass "$name ($(wc -l < chosen) of $(wc -l < sectors) sectors put back)"
}

# images of other shapes from the host must be left as they are
for shape in "4M 1024" "300M 1024" "64M 2048" "600M 4096"; do
    name="host: nothing wrong, ${shape% *} with ${shape#* }-byte blocks"
    truncate -s "${shape% *}" shape.img
    mke2fs -q -F -t ext2 -b "${shape#* }" shape.img > out 2>&1
    debugfs -w -f populate shape.img > /dev/null 2>&1
    if "$fsck" -fn shape.img > out 2>&1; then
        pass "$name"
    else
        fail "$name" "$(head -n 2 out | tr '\n' ' ')"
    fi
    rm -f shape.img
done

for kind in own1k own2k own4k host1k host2k host4k; do
    if ! base $kind; then
        fail "$kind" "the image to start from could not be made: $(tail -n 1 out) $(complaint)"
        continue
    fi
    block_size=$(field $kind.img 'Block size')
    inode_size=$(field $kind.img 'Inode size')
    big=$(inode_of $kind.img /a/big)
    s1=$(inode_of $kind.img /a/b/s1)
    dir_a=$(inode_of $kind.img /a)
    dir_b=$(inode_of $kind.img /a/b)
    dir_c=$(inode_of $kind.img /a/b/c)
    big_block=$(debugfs -R "bmap /a/big 0" $kind.img 2> /dev/null)
    free_block=$(debugfs -R "ffb 1" $kind.img 2> /dev/null | sed 's/[^0-9]//g')
    free_inode=$(debugfs -R "ffi" $kind.img 2> /dev/null | sed 's/[^0-9]//g')
    table=$(dumpe2fs $kind.img 2> /dev/null | sed -n 's/^ *Inode table at \([0-9]*\)-.*/\1/p' | head -n 1)
    # the first block of the directory /a, whose entries are '.', '..', 'b', 'big', ...
    dir_at=$(($(debugfs -R "bmap /a 0" $kind.img 2> /dev/null) * block_size))
    descriptors_at=$((block_size == 1024 ? 2048 : block_size))
    backup=$((block_size * 8 + (block_size == 1024 ? 1 : 0)))

    # an image with nothing wrong
    name="$kind: nothing wrong"
    fresh $kind
    if ! "$fsck" -fn case.img > out 2>&1; then
        fail "$name" "-n finds: $(head -n 2 out | tr '\n' ' ')"
    elif ! cmp -s case.img $kind.img; then
        fail "$name" "-n changed the image"
    elif ! "$fsck" -p case.img > out 2>&1 || ! grep -q ': clean, ' out || ! cmp -s case.img $kind.img; then
        fail "$name" "a clean image was not passed over: $(head -n 2 out | tr '\n' ' ')"
    elif ! "$fsck" -fy case.img > out 2>&1; then
        fail "$name" "-y finds: $(head -n 2 out | tr '\n' ' ')"
    elif [ "$(body case.img)" != "$(body $kind.img)" ]; then
        fail "$name" "-y changed more than the superblock"
    elif ! clean case.img; then
        fail "$name" "e2fsck after -y: $(complaint)"
    else
        pass "$name"
    fi

    # not unmounted, and the superblock's totals out of date: what any power cut leaves
    name="$kind: not unmounted, totals out of date"
    fresh $kind
    printf 'ssv state 0\nssv free_blocks_count 7\nssv free_inodes_count 7\n' | debugfs -w -f - case.img > /dev/null 2>&1
    "$fsck" -n case.img > out 2>&1
    rc=$?
    "$fsck" -p case.img > out2 2>&1
    rc2=$?
    case $kind in host*) want=1 ;; *) want=0 ;; esac
    if grep -q ': clean, ' out || [ $rc != $((want * 4)) ]; then
        fail "$name" "-n gave exit status $rc: $(head -n 2 out | tr '\n' ' ')"
    elif [ $rc2 != $want ]; then
        fail "$name" "-p gave exit status $rc2: $(head -n 2 out2 | tr '\n' ' ')"
    elif ! clean case.img || [ "$(field case.img 'Filesystem state')" != clean ]; then
        fail "$name" "e2fsck after the repair: $(complaint)"
    else
        pass "$name"
    fi

    # e2fsck says nothing of a missing lost+found when it may not make one
    for how in "none:rmdir lost+found" "a file:rmdir lost+found
write tiny.bin lost+found"; do
        name="$kind: lost+found ${how%%:*}"
        fresh $kind
        printf '%s\n' "${how#*:}" | debugfs -w -f - case.img > /dev/null 2>&1
        "$fsck" -fn case.img > out 2>&1
        rc=$?
        "$fsck" -fy case.img > out2 2>&1
        rc2=$?
        if [ $rc != 0 ] || [ $rc2 != 1 ]; then
            fail "$name" "-n gave exit status $rc and -y $rc2: $(tail -n 2 out2 | tr '\n' ' ')"
        elif ! clean case.img; then
            fail "$name" "e2fsck after the repair: $(complaint)"
        elif ! debugfs -R "stat /lost+found" case.img 2> /dev/null | grep -q 'Type: directory'; then
            fail "$name" "there is still no lost+found"
        else
            pass "$name"
        fi
    done

    damage $kind "a file's inode zeroed" "clri /a/big" "small=small.bin d/big2=big.bin"
    damage $kind "a directory's inode zeroed" "clri /a/b" "lost+found/#$s1=small.bin lost+found/#$dir_c/s2=small.bin"
    damage $kind "the root's inode zeroed" "clri <2>" "lost+found/#$dir_a/hard=small.bin lost+found/#$dir_a/b/s1=small.bin"
    damage $kind "a file's blocks marked free" "freeb $big_block 8" "a/big=big.bin"
    damage $kind "a file's inode marked free" "freei /small" "small=small.bin"
    damage $kind "a directory's inode marked free" "freei /a/b" "a/b/c/s2=small.bin"
    damage $kind "blocks marked in use that nothing has" "setb $free_block 5"
    damage $kind "an inode marked in use that nothing has" "seti <$free_inode>"
    damage $kind "one name more counted than a file has" "sif /small links_count 3" "small=small.bin"
    damage $kind "one name fewer counted than a file has" "sif /small links_count 1" "a/hard=small.bin"
    damage $kind "a directory's count of names wrong" "sif /a links_count 9"
    damage $kind "the root's count of names zero" "sif <2> links_count 0" "small=small.bin"
    damage $kind "a file with no name left" "unlink /a/big" "lost+found/#$big=big.bin"
    damage $kind "an empty file with no name left" "unlink /d/empty"
    damage $kind "a directory with no name left" "unlink /a/b" "lost+found/#$dir_b/s1=small.bin lost+found/#$dir_b/c/s2=small.bin"
    damage $kind "a file deleted with its count of names left" "kill_file /d/big2" "d/big2=big.bin"
    damage $kind "a directory deleted with its count of names left" "kill_file /a/b" "a/b/c/s2=small.bin"
    damage $kind "a name left for a deleted file" "$(printf 'kill_file /d/big2\nsif /d/big2 links_count 0')" "a/big=big.bin"
    damage $kind "a name left for a deleted directory" "$(printf 'kill_file /a/b\nsif /a/b links_count 0')" "lost+found/#$s1=small.bin"
    damage $kind "a name left for a file with no names counted" "sif /a/big links_count 0"
    damage $kind "a time of deletion on a file in use" "sif /small dtime 1000000000" "small=small.bin"
    damage $kind "a low time of deletion" "$(printf 'kill_file /d/big2\nunlink /d/big2\nsif <%s> dtime 9' "$(inode_of $kind.img /d/big2)")"
    damage $kind "a group's count of free blocks wrong" "set_bg 0 free_blocks_count 3"
    damage $kind "a group's count of free inodes wrong" "set_bg 1 free_inodes_count 3"
    damage $kind "a group's count of directories wrong" "set_bg 0 used_dirs_count 99"
    damage $kind "a size smaller than the blocks" "sif /a/big size 100"
    damage $kind "a count of sectors wrong" "sif /a/big blocks 2" "a/big=big.bin"
    damage $kind "a directory's size wrong" "sif /a size 12345" "a/big=big.bin"
    damage $kind "a block address outside the file system" "sif /a/big block[2] 99999999"
    damage $kind "a block address in the inode table" "sif /a/big block[2] $table"
    damage $kind "a block that two files have" "sif /small block[0] $big_block" "a/big=big.bin"
    damage $kind "an indirect block that two files have" "$(printf 'sif /d/big2 block[IND] %s' "$(debugfs -R "stat /a/big" $kind.img 2> /dev/null | sed -n 's/.*(IND):\([0-9]*\).*/\1/p')")" "a/big=big.bin"
    damage $kind "a directory's block address zeroed" "sif /many block[0] 0"
    damage $kind "a directory with no blocks" "sif /a/b/c block[0] 0" "a/b/s1=small.bin"
    damage $kind "a directory turned into a file" "sif /a/b mode 0100644" "lost+found/#$s1=small.bin"
    damage $kind "a file of no kind" "sif /small mode 0"
    damage $kind "a symbolic link's length wrong" "sif /a/link size 30"
    damage $kind "a long symbolic link's length wrong" "sif /d/longlink size 30"
    damage $kind "a fragment address" "sif /small faddr 7" "small=small.bin"
    damage $kind "a second name for a directory" "link /a/b /d/b2" "a/b/s1=small.bin"
    damage $kind "two directories inside each other" "$(printf 'link /a/b /a/b/c/loop\nunlink /a/b')" "lost+found/#$dir_b/s1=small.bin"
    damage $kind "everything a crash in a rename leaves" "$(printf 'link /a/big /d/moved\nssv state 0\nssv free_blocks_count 1\nsetb %s 3\nseti <%s>' "$free_block" "$free_inode")" "d/moved=big.bin"

    fresh $kind
    poke case.img $((dir_at + 31)) 1
    smash $kind "an entry marked as the wrong kind of file" "a/b/s1=small.bin"
    fresh $kind
    poke case.img $((dir_at + 28)) 3 0
    smash $kind "an entry of a length there cannot be" "lost+found/#$big=big.bin"
    fresh $kind
    poke case.img $((dir_at + 24)) 255 255 255 0
    smash $kind "an entry for an inode number past the last"
    fresh $kind
    poke case.img $((dir_at + 24)) 5 0 0 0
    smash $kind "an entry for an inode the file system keeps"
    fresh $kind
    poke case.img $dir_at 2 0 0 0
    smash $kind "'.' leading somewhere else" "a/big=big.bin"
    fresh $kind
    poke case.img $((dir_at + 8)) 120
    smash $kind "no '.'" "a/big=big.bin"
    fresh $kind
    poke case.img $((dir_at + 12)) 11 0 0 0
    smash $kind "'..' leading somewhere else" "a/big=big.bin"
    fresh $kind
    poke case.img $((dir_at + 18)) 1
    smash $kind "no '..'" "a/big=big.bin"
    fresh $kind
    poke case.img $((dir_at + 9)) 120
    smash $kind "something after the name of '.'" "a/big=big.bin"
    fresh $kind
    poke case.img $((dir_at + 42)) 1
    poke case.img $((dir_at + 44)) 98
    smash $kind "two entries of one name" "a/b/s1=small.bin"
    fresh $kind
    poke case.img $((dir_at + 44)) 47
    smash $kind "a name with a slash in it"
    fresh $kind
    dd if=/dev/zero of=case.img bs=$block_size seek=$((dir_at / block_size)) count=1 conv=notrunc 2> /dev/null
    smash $kind "a directory block of zeros" "lost+found/#$big=big.bin lost+found/#$dir_b/s1=small.bin"
    fresh $kind
    dd if=big.bin of=case.img bs=$block_size seek=$((dir_at / block_size)) count=1 conv=notrunc 2> /dev/null
    smash $kind "a directory block of noise" "lost+found/#$big=big.bin lost+found/#$dir_b/s1=small.bin"
    fresh $kind
    dd if=big.bin of=case.img bs=$block_size seek=$(debugfs -R "stat /a/big" case.img 2> /dev/null | sed -n 's/.*(IND):\([0-9]*\).*/\1/p') count=1 conv=notrunc 2> /dev/null
    smash $kind "an indirect block of noise" "small=small.bin d/big2=big.bin"
    fresh $kind
    dd if=/dev/zero of=case.img bs=$block_size seek=$table count=1 conv=notrunc 2> /dev/null
    smash $kind "the first block of inodes zeroed"
    fresh $kind
    dd if=big.bin of=case.img bs=512 seek=$((table * block_size / 512 + 1)) count=1 conv=notrunc 2> /dev/null
    smash $kind "noise in the inodes the file system keeps for itself" "small=small.bin a/big=big.bin"
    fresh $kind
    dd if=big.bin of=case.img bs=512 seek=$((table * block_size / 512 + (big - 1) * inode_size / 512)) count=1 conv=notrunc 2> /dev/null
    smash $kind "noise in a sector of inodes" "many/a-file-with-quite-a-long-name-100=tiny.bin"
    fresh $kind
    dd if=/dev/zero of=case.img bs=1 seek=$descriptors_at count=64 conv=notrunc 2> /dev/null
    smash $kind "the group descriptors zeroed" "small=small.bin a/big=big.bin"
    fresh $kind
    poke case.img $((descriptors_at + 8)) $(((table + 3) % 256))
    smash $kind "the group descriptors pointing at the wrong inodes" "small=small.bin a/big=big.bin"

    # a superblock that is gone needs to be asked for by its copy
    name="$kind: the superblock zeroed"
    fresh $kind
    dd if=/dev/zero of=case.img bs=1024 seek=1 count=1 conv=notrunc 2> /dev/null
    "$fsck" -fn case.img > out 2>&1
    rc=$?
    "$fsck" -y -b $backup case.img > out2 2>&1
    rc2=$?
    if [ $rc != 8 ]; then
        fail "$name" "without -b the exit status was $rc and not 8"
    elif [ $rc2 != 1 ]; then
        fail "$name" "-b $backup gave exit status $rc2: $(tail -n 2 out2 | tr '\n' ' ')"
    elif ! clean case.img; then
        fail "$name" "e2fsck after the repair: $(complaint)"
    elif ! debugfs -R "cat a/big" case.img 2> /dev/null | cmp -s - big.bin; then
        fail "$name" "a/big did not come through"
    else
        pass "$name"
    fi

    case $kind in
    host*)
        attributes=$(debugfs -R "stat /small" $kind.img 2> /dev/null | sed -n 's/.*File ACL: \([0-9]*\).*/\1/p')
        if [ "${attributes:-0}" = 0 ] || [ "$(debugfs -R "stat /many" $kind.img 2> /dev/null | sed -n 's/.*Flags: \(0x[0-9a-f]*\).*/\1/p')" != 0x1000 ]; then
            fail "$kind" "the image has no block of attributes or no indexed directory to try"
            continue
        fi
        fresh $kind
        poke case.img $((attributes * block_size + 4)) 5
        smash $kind "an attribute block's count of users wrong" "small=small.bin"
        fresh $kind
        poke case.img $((attributes * block_size)) 0 0 0 0
        smash $kind "an attribute block that is not one" "small=small.bin"
        damage $kind "an attribute block address outside the file system" "sif /small file_acl 99999999" "small=small.bin"
        damage $kind "a file with an attribute block cleared" "clri /small" "a/big=big.bin"
        damage $kind "a file unlinked in an indexed directory" "unlink /many/a-file-with-quite-a-long-name-180"
        damage $kind "the list of blocks to grow into damaged" "sif <7> block[DIND] 0" "small=small.bin a/big=big.bin"
        damage $kind "an index flag on a file" "sif /small flags 0x1000" "small=small.bin"

        # an index that cannot be vouched for after a crash is dropped
        name="$kind: not unmounted, with an indexed directory"
        fresh $kind
        debugfs -w -R "ssv state 0" case.img > /dev/null 2>&1
        "$fsck" -p case.img > out 2>&1
        rc=$?
        if [ $rc != 1 ]; then
            fail "$name" "-p gave exit status $rc: $(tail -n 2 out | tr '\n' ' ')"
        elif ! clean case.img; then
            fail "$name" "e2fsck after the repair: $(complaint)"
        elif ! debugfs -R "stat /many" case.img 2> /dev/null | grep -q 'Flags: 0x0'; then
            fail "$name" "the directory is still marked as indexed"
        else
            pass "$name"
        fi
        ;;
    esac

    cp --sparse=always $kind.img after.img
    debugfs -w -f activity after.img > /dev/null 2>&1
    cp --sparse=always after.img after2.img
    debugfs -w -f activity2 after2.img > /dev/null 2>&1
    if ! clean after.img || ! clean after2.img; then
        fail "$kind" "the image after the activity is not clean: $(complaint)"
        continue
    fi
    seed=1
    for stage in "$kind.img after.img" "after.img after2.img"; do
        cmp -l $stage | awk '{ s = int(($1 - 1) / 512); if (s != last) print s; last = s }' > sectors
        count=0
        while [ $count -lt "${EXT2_SEEDS:-6}" ]; do
            rollback $kind $stage $seed
            seed=$((seed + 1))
            count=$((count + 1))
        done
    done
    rm -f $kind.img after.img after2.img
done

# more files without a directory than lost+found has room for until it is given more blocks
name="own1k: 1300 files with no name left"
truncate -s 20M case.img
"$mkfs" -q case.img > out 2>&1
{
    echo "mkdir crowd"
    i=0
    while [ $i -lt 1300 ]; do
        echo "write tiny.bin crowd/f$i"
        i=$((i + 1))
    done
} | debugfs -w -f - case.img > /dev/null 2>&1
last=$(inode_of case.img /crowd/f1299)
debugfs -w -R "clri /crowd" case.img > /dev/null 2>&1
check_repair "$name" case.img "lost+found/#$last=tiny.bin"

exit $status
