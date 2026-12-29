#!/bin/sh
# Builds mkfs.ext2 and fsck.ext2 as programs for this machine, with the address and
# undefined-behaviour sanitizers on, and tries them against e2fsprogs: e2fsck must find
# nothing wrong with what mkfs.ext2 makes, nor with what fsck.ext2 has repaired.
#
#   tests/tools/ext2.sh
#
# The kinds of image are tried at the same time, in as many jobs as there are processors.
#
# EXT2_SEEDS=20 tries that many power cuts at each of two moments on each kind of image
# instead of 6. EXT2_KINDS="host1k ext4" tries only those kinds, and EXT2_KEEP=DIRECTORY keeps there
# what each repair that failed had to begin with.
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
${CC:-cc} $flags -I "$repo/kernel" -o "$work/mkfs.ext2" "$repo/user/bin/mkfs.ext2.c" "$repo/kernel/core/crc.c" || exit 1
ln -s mkfs.ext2 "$work/mkfs.ext4"
${CC:-cc} $flags -I "$repo/kernel" -o "$work/fsck.ext2" "$repo/user/bin/fsck.ext2.c" "$repo/kernel/fs/journal.c" \
    "$repo/kernel/core/crc.c" || exit 1
mkfs="$work/mkfs.ext2"
mkfs4="$work/mkfs.ext4"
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
    [ -z "$EXT2_KEEP" ] || cp --sparse=always before.img "$EXT2_KEEP/$(echo "$1" | tr -c 'a-z0-9\n' -).img" 2> /dev/null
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

# the same noise every time, so that a failure can be had again
noise() {
    LC_ALL=C awk -v seed="$1" -v count="$2" 'BEGIN { srand(seed); for (i = 0; i < count; i++) printf "%c", int(rand() * 256) }'
}
noise 1 300000 > big.bin

made_by=$mkfs
made_inode=128
made_features="filetype sparse_super large_file"
# mkfs_case NAME SIZE BLOCK_SIZE [OPTIONS...]
mkfs_case() {
    name="${made_by##*/} $1"
    size=$2
    block_size=$3
    shift 3
    rm -f mkfs.img
    # noise in the place of the journal and the first table of inodes, which mkfs.ext4 does not clear
    [ "$made_by" = "$mkfs" ] || cat big.bin big.bin big.bin big.bin > mkfs.img
    truncate -s "$size" mkfs.img
    # what a card held before must not be taken for part of the new file system
    printf 'U\252' | dd of=mkfs.img bs=1 seek=510 conv=notrunc 2> /dev/null
    if ! "$made_by" -q "$@" mkfs.img > out 2>&1; then
        fail "$name" "it failed: $(tail -n 2 out)"
        return
    fi
    clean mkfs.img || { fail "$name" "e2fsck: $(complaint)"; return; }
    [ "$(field mkfs.img 'Block size')" = "$block_size" ] || { fail "$name" "the block size is $(field mkfs.img 'Block size')"; return; }
    [ "$(field mkfs.img 'Inode size')" = $made_inode ] || { fail "$name" "the inode size is not $made_inode"; return; }
    [ "$(field mkfs.img 'Filesystem features')" = "$made_features" ] ||
        { fail "$name" "the features are $(field mkfs.img 'Filesystem features')"; return; }
    "$fsck" -fn mkfs.img > out 2>&1 || { fail "$name" "fsck.ext2: $(head -n 2 out)"; return; }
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

made_by=$mkfs4
made_inode=256
made_features="has_journal ext_attr filetype extent sparse_super large_file huge_file dir_nlink extra_isize metadata_csum"
mkfs_case "2100 KB" 2100K 1024
mkfs_case "23 MB" 23M 1024
mkfs_case "23 MB, 2048-byte blocks" 23M 2048 -b 2048
mkfs_case "23 MB, 4096-byte blocks" 23M 4096 -b 4096
mkfs_case "100 MB, an inode for every KB" 100M 1024 -i 1024
mkfs_case "a last group too short to keep (8200 KB)" 8200K 1024
mkfs_case "512 MB" 512M 4096
mkfs_case "512 MB, 1024-byte blocks" 512M 1024 -b 1024
mkfs_case "2 GB, 1024-byte blocks" 2G 1024 -b 1024
mkfs_case "2 GB, 2048-byte blocks, an inode for every 4 KB" 2G 2048 -b 2048 -i 4096
mkfs_case "40 GB" 40G 4096

# the old journal would be in the same blocks, with the same numbers for its transactions
name="mkfs.ext4 leaves nothing of an earlier journal"
"$mkfs4" -q mkfs.img 5000 > out 2>&1
journal_at=$(debugfs -R "bmap <8> 1" mkfs.img 2> /dev/null)
yes journal | dd of=mkfs.img bs=1024 seek="${journal_at:-0}" count=1023 iflag=fullblock conv=notrunc 2> /dev/null
"$mkfs4" -q mkfs.img 5000 >> out 2>&1
if [ "${journal_at:-0}" = 0 ] || [ "$(debugfs -R "bmap <8> 1" mkfs.img 2> /dev/null)" != "$journal_at" ]; then
    fail "$name" "the journal is not where it was: $(tail -n 1 out)"
elif ! dd if=mkfs.img bs=1024 skip="$journal_at" count=1023 2> /dev/null | cmp -s -n 1047552 - /dev/zero; then
    fail "$name" "it does"
else
    pass "$name"
fi

name="mkfs.ext4 refuses a device with no room for a journal"
truncate -s 1M small.img
if "$mkfs4" -q small.img > out 2>&1 || ! grep -q "too small for ext4's journal" out; then fail "$name" "$(tail -n 1 out)"; else pass "$name"; fi
rm small.img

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

noise 2 40000 > mid.bin
noise 3 5000 > small.bin
noise 4 100 > tiny.bin
noise 5 600 > attr.bin
: > empty.bin
# 400 pieces with gaps between them, for which extents need a tree of two or three levels
python3 -c 'f = open("gaps.bin", "wb")
for i in range(400): f.seek(i * 8192); f.write(b"%04d" % i * 256)' || exit 1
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
    # ext3, and ext4 as it is made now, with small blocks, with the newest features and as it was at first
    ext3) truncate -s 40M "$kind.img" && mke2fs -q -F -t ext3 -b 1024 "$kind.img" ;;
    ext4) truncate -s 160M "$kind.img" && mke2fs -q -F -t ext4 -b 4096 "$kind.img" ;;
    ext4small) truncate -s 40M "$kind.img" && mke2fs -q -F -t ext4 -b 1024 "$kind.img" ;;
    ext4new) truncate -s 60M "$kind.img" && mke2fs -q -F -t ext4 -b 2048 -O orphan_file,metadata_csum_seed "$kind.img" ;;
    ext4old) truncate -s 40M "$kind.img" &&
        mke2fs -q -F -t ext4 -b 1024 -I 128 -O ^metadata_csum,uninit_bg,^64bit,^flex_bg "$kind.img" ;;
    own-ext4) truncate -s 40M "$kind.img" && "$mkfs4" -q "$kind.img" ;;
    own-ext4-4k) truncate -s 160M "$kind.img" && "$mkfs4" -q -b 4096 "$kind.img" ;;
    ext4bare) truncate -s 40M "$kind.img" && mke2fs -q -F -t ext4 -b 1024 -O ^has_journal "$kind.img" ;;
    esac > out 2>&1 || return 1
    debugfs -w -f populate.many "$kind.img" > /dev/null 2>&1
    # e2fsck -D gives the directory of several blocks the index Linux would have given it
    case $kind in host* | ext*) e2fsck -fyD "$kind.img" > /dev/null 2>&1 ;; esac
    debugfs -w -f populate "$kind.img" > /dev/null 2>&1
    case $kind in ext* | own-*) printf 'write gaps.bin gaps\nwrite gaps.bin gaps2\n' | debugfs -w -f - "$kind.img" > /dev/null 2>&1 ;; esac
    # an attribute too large for the inode gets a block
    case $kind in host* | ext* | own-*) debugfs -w -R "ea_set -f attr.bin /small user.note" "$kind.img" > /dev/null 2>&1 ;; esac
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
    cp --sparse=always case.img before.img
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

# journal_case NAME [OPTIONS...]: the changes from $kind.img to after.img are only in the journal, as
# journal.py puts them there, some of them damaged if the options say so.
journal_case() {
    name="$kind: a journal to be written back, $1"
    shift
    python3 "$repo/tests/tools/journal.py" $kind.img after.img case.img "$@" > out 2>&1 ||
        { fail "$name" "journal.py: $(tail -n 1 out)"; return; }
    cp --sparse=always case.img before.img
    "$fsck" -n case.img > out 2>&1
    rc=$?
    [ $rc = 4 ] || { fail "$name" "-n gave exit status $rc and not 4: $(tail -n 2 out | tr '\n' ' ')"; return; }
    cmp -s case.img before.img || { fail "$name" "-n changed the image"; return; }
    "$fsck" -p case.img > out 2>&1
    rc=$?
    [ $rc = 1 ] || { fail "$name" "-p gave exit status $rc and not 1: $(tail -n 2 out | tr '\n' ' ')"; return; }
    clean case.img || { fail "$name" "e2fsck after the repair: $(complaint)"; return; }
    case $* in
    *--damage*) ;;
    *) debugfs -R "cat e/h" case.img 2> /dev/null | cmp -s - small.bin && debugfs -R "cat many/another" case.img 2> /dev/null | cmp -s - mid.bin ||
        { fail "$name" "what it had did not come through"; return; } ;;
    esac
    "$fsck" -fn case.img > out 2>&1 || { fail "$name" "a second run finds: $(head -n 2 out | tr '\n' ' ')"; return; }
    pass "$name"
}

# Everything that is tried on one kind of image.
try_kind() {
    kind=$1
    if ! base $kind; then
        fail "$kind" "the image to start from could not be made: $(tail -n 1 out) $(complaint)"
        return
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
    features=" $(field $kind.img 'Filesystem features') "
    case $features in *" extent "*) extents=yes plain=0x80000 indexed=0x81000 ;; *) extents=no plain=0x0 indexed=0x1000 ;; esac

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
    case $kind in host* | ext*) want=1 ;; *) want=0 ;; esac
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
    if [ $extents = yes ]; then
        # in an inode the first extent has its place in block[3], its length in block[4] and its start in block[5]
        gaps_node=$(debugfs -R "ex /gaps" $kind.img 2> /dev/null | awk '$1 == "0/" { print $8; exit }')
        gaps_leaf=$(debugfs -R "ex /gaps" $kind.img 2> /dev/null | awk '$1 == $2 "/" { print last; exit } { last = $8 }')
        damage $kind "an extent outside the file system" "sif /a/big block[5] 99999999"
        damage $kind "an extent in the inode table" "sif /a/big block[5] $table"
        damage $kind "an extent that two files have" "sif /small block[5] $big_block" "a/big=big.bin"
        damage $kind "an extent with no length" "sif /small block[4] 0" "a/big=big.bin"
        damage $kind "a directory with an extent that was never written" "sif /a/b block[4] 32769" "a/b/s1=small.bin"
        damage $kind "a gap in a directory" "sif /a/b block[3] 1" "lost+found/#$s1=small.bin"
        damage $kind "no list of extents" "sif /a/big block[0] 0" "small=small.bin"
        damage $kind "a list of extents that is longer than it can be" "sif /a/big block[0] 0x9f30a" "small=small.bin"
        damage $kind "a tree of extents that is too deep" "sif /a/big block[1] 0x90004" "small=small.bin"
        damage $kind "a block of extents outside the file system" "sif /gaps block[4] 99999999" "gaps2=gaps.bin"
        damage $kind "a block of extents that two files have" "sif /gaps2 block[4] $gaps_node" "gaps=gaps.bin"
        damage $kind "a block of extents that is another file's contents" "sif /gaps2 block[4] $big_block" "gaps=gaps.bin a/big=big.bin"
        damage $kind "a block of extents said to begin elsewhere" "sif /gaps block[3] 1" "gaps=gaps.bin"
        fresh $kind
        dd if=big.bin of=case.img bs=$block_size seek=$gaps_node count=1 conv=notrunc 2> /dev/null
        smash $kind "a block of extents of noise" "gaps2=gaps.bin"
        fresh $kind
        poke case.img $((gaps_leaf * block_size + 12 + 12 * 5 + 4)) 9
        smash $kind "extents that overlap" "gaps2=gaps.bin"
    else
        damage $kind "a block address outside the file system" "sif /a/big block[2] 99999999"
        damage $kind "a block address in the inode table" "sif /a/big block[2] $table"
        damage $kind "a block that two files have" "sif /small block[0] $big_block" "a/big=big.bin"
        damage $kind "an indirect block that two files have" "$(printf 'sif /d/big2 block[IND] %s' "$(debugfs -R "stat /a/big" $kind.img 2> /dev/null | sed -n 's/.*(IND):\([0-9]*\).*/\1/p')")" "a/big=big.bin"
    fi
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
    if [ $extents = no ]; then
        fresh $kind
        dd if=big.bin of=case.img bs=$block_size seek=$(debugfs -R "stat /a/big" case.img 2> /dev/null | sed -n 's/.*(IND):\([0-9]*\).*/\1/p') count=1 conv=notrunc 2> /dev/null
        smash $kind "an indirect block of noise" "small=small.bin d/big2=big.bin"
    fi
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

    attributes=$(debugfs -R "stat /small" $kind.img 2> /dev/null | sed -n 's/.*File ACL: \([0-9]*\).*/\1/p')
    case $kind in
    host* | ext*)
        if [ "${attributes:-0}" = 0 ] || [ "$(debugfs -R "stat /many" $kind.img 2> /dev/null | sed -n 's/.*Flags: \(0x[0-9a-f]*\).*/\1/p')" != $indexed ]; then
            fail "$kind" "the image has no block of attributes or no indexed directory to try"
            return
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
        damage $kind "an index flag on a file" "sif /small flags $indexed" "small=small.bin"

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
        elif ! debugfs -R "stat /many" case.img 2> /dev/null | grep -q "Flags: $plain\$"; then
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
        return
    fi
    case $features in
    *" has_journal "*)
        sums=0
        case $features in *" metadata_csum "*) sums=3 ;; esac
        case $features in *" 64bit "*) wide=--bits64 ;; *) wide= ;; esac
        journal_case "in one piece" --csum $sums $wide
        journal_case "in five pieces, with blocks taken back, around the end" --csum $sums $wide --transactions 5 --revoke --start 1000
        journal_case "older than the checksums" $wide --transactions 3 --tail
        for part in descriptor commit; do
            journal_case "with a damaged $part" --csum 3 $wide --transactions 4 --damage $part
        done
        journal_case "with damaged contents" --csum 3 $wide --transactions 4 --damage data

        journal_at=$(debugfs -R "bmap <8> 0" $kind.img 2> /dev/null)
        name="$kind: a journal to be written back, asked for with a copy of the superblock"
        python3 "$repo/tests/tools/journal.py" $kind.img after.img case.img --csum $sums $wide > out 2>&1
        dd if=/dev/zero of=case.img bs=1024 seek=1 count=1 conv=notrunc 2> /dev/null
        "$fsck" -y -b $backup case.img > out 2>&1
        rc=$?
        if [ $rc != 1 ]; then
            fail "$name" "-b $backup gave exit status $rc: $(tail -n 2 out | tr '\n' ' ')"
        elif ! clean case.img; then
            fail "$name" "e2fsck after the repair: $(complaint)"
        elif ! debugfs -R "cat e/h" case.img 2> /dev/null | cmp -s - small.bin; then
            fail "$name" "what it had did not come through"
        else
            pass "$name"
        fi
        fresh $kind
        dd if=big.bin of=case.img bs=$block_size seek=$journal_at count=1 conv=notrunc 2> /dev/null
        smash $kind "a journal that is not one" "a/big=big.bin"
        damage $kind "the journal's inode zeroed" "clri <8>" "a/big=big.bin"
        name="$kind: a journal to be written back that is not one"
        fresh $kind
        debugfs -w -R "feature needs_recovery" case.img > /dev/null 2>&1
        dd if=big.bin of=case.img bs=$block_size seek=$journal_at count=1 conv=notrunc 2> /dev/null
        if ! "$fsck" -y case.img > out 2>&1 && clean case.img; then pass "$name"; else fail "$name" "$(tail -n 2 out | tr '\n' ' ') $(complaint)"; fi

        # one file with no name left and one being cut short to 5000 bytes
        big2=$(inode_of $kind.img /d/big2)
        case $features in
        *" orphan_file "*)
            name="$kind: a file of orphans that Linux had begun"
            fresh $kind
            debugfs -w -R "feature orphan_present" case.img > /dev/null 2>&1
            if "$fsck" -p case.img > out 2>&1 && clean case.img && ! dumpe2fs -h case.img 2> /dev/null | grep -q orphan_present
            then pass "$name"; else fail "$name" "$(tail -n 2 out | tr '\n' ' ') $(complaint)"; fi
            ;;
        esac
        damage $kind "files being deleted and cut short" "$(printf 'unlink /d/big2\nsif <%s> links_count 0\nsif <%s> dtime %s\nsif /a/big size 5000\nssv last_orphan %s' "$big2" "$big2" "$big" "$big2")" "small=small.bin"
        ;;
    esac
    case $features in
    *" metadata_csum "*)
        inode_at=$(debugfs -R "imap /a/big" $kind.img 2> /dev/null | sed -n 's/.*located at block \([0-9]*\), offset 0x\([0-9a-f]*\).*/\1 0x\2/p')
        fresh $kind
        poke case.img $((${inode_at% *} * block_size + ${inode_at#* } + 16)) 1 2 3 4
        smash $kind "a wrong checksum of an inode" "a/big=big.bin"
        fresh $kind
        poke case.img $((dir_at + block_size - 1)) $(($(od -An -tu1 -j $((dir_at + block_size - 1)) -N 1 case.img) ^ 77))
        smash $kind "a wrong checksum of a directory" "a/big=big.bin"
        fresh $kind
        poke case.img $((dir_at + block_size - 5)) 0
        smash $kind "a directory with no place for its checksum" "a/big=big.bin"
        case $features in
        *" dir_index "*)
            many_at=$(($(debugfs -R "bmap /many 0" $kind.img 2> /dev/null) * block_size))
            fresh $kind
            poke case.img $((many_at + 36)) 99
            smash $kind "a wrong checksum of a directory's index" "many/a-file-with-quite-a-long-name-100=tiny.bin"
            ;;
        esac
        fresh $kind
        poke case.img $((descriptors_at + 30)) 1 2
        smash $kind "a wrong checksum of a group descriptor" "a/big=big.bin"
        # the descriptor's checksum is then wrong too
        fresh $kind
        poke case.img $((descriptors_at + 24)) 1 2
        smash $kind "a wrong checksum of the map of blocks and of the descriptor" "a/big=big.bin"
        fresh $kind
        poke case.img $((descriptors_at + 26)) 1 2
        smash $kind "a wrong checksum of the map of inodes and of the descriptor" "a/big=big.bin"
        case $features in
        *" 64bit "*)
            damage $kind "a wrong checksum of the map of blocks" "set_bg 0 block_bitmap_csum 5" "a/big=big.bin"
            damage $kind "a wrong checksum of the map of inodes" "set_bg 0 inode_bitmap_csum 5" "a/big=big.bin"
            ;;
        esac
        fresh $kind
        poke case.img $((1024 + 1020)) 1 2 3 4
        smash $kind "a wrong checksum of the superblock" "a/big=big.bin"
        fresh $kind
        poke case.img $((attributes * block_size + 16)) 1 2 3 4
        smash $kind "a wrong checksum of an attribute block" "small=small.bin"
        ;;
    esac
    seed=1
    for stage in "$kind.img after.img" "after.img after2.img"; do
        # a file system that is mounted for writing says so in its superblock
        for image in $stage; do
            cp --sparse=always "$image" "mounted-$image"
            debugfs -w -R "ssv state 0" "mounted-$image" > /dev/null 2>&1
        done
        stage="mounted-${stage% *} mounted-${stage#* }"
        cmp -l $stage | awk '{ s = int(($1 - 1) / 512); if (s != last) print s; last = s }' > sectors
        count=0
        while [ $count -lt "${EXT2_SEEDS:-6}" ]; do
            rollback $kind $stage $seed
            seed=$((seed + 1))
            count=$((count + 1))
        done
    done
    rm -f $kind.img after.img after2.img mounted-*.img
}

# Each kind has a directory to work in, and what it says is shown when it is done, in the order below.
kinds=${EXT2_KINDS:-own1k own2k own4k host1k host2k host4k ext3 ext4 ext4small ext4new ext4old ext4bare own-ext4 own-ext4-4k}
export EXT2_SEEDS
for kind in $kinds; do
    mkdir "$kind"
    ln -s "$work"/*.bin "$work"/populate "$work"/populate.many "$work"/activity "$work"/activity2 "$kind/"
done
for kind in $kinds; do echo "$kind"; done | {
    while read -r kind; do
        # one more is begun when any has ended
        while [ "$(ls -d ./*/running 2> /dev/null | wc -l)" -ge "$(nproc)" ]; do sleep 0.1; done
        : > "$kind/running"
        (cd "$kind" && { try_kind "$kind" > result 2>&1; echo "$status" > status; rm running; }) &
    done
    wait
}
for kind in $kinds; do
    cat "$kind/result"
    [ "$(cat "$kind/status")" = 0 ] || status=1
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
