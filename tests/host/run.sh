#!/bin/sh
# Builds the parts of the kernel that do not touch hardware as programs for this machine,
# with the address and undefined-behaviour sanitizers on, and runs their tests.
#
#   tests/host/run.sh
#
# PIMIX_BOARD is the board whose settings the kernel's parts are built with, plus2w if not set.
set -e
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

flags="-std=c11 -Wall -Wextra -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"
flags="$flags -D_DEFAULT_SOURCE -DPIMIX_HOST_TEST -I$repo/kernel -I$repo/include -I$here"
flags="$flags -I$repo/boards/${PIMIX_BOARD:-plus2w}"
status=0
names=
# where test_ext2 finds what makes a journal
export PIMIX_TEST_TOOLS="$repo/tests/tools"

# a small tree for the boot archive that the file layer's test unpacks
mkdir -p "$work/root/etc" "$work/root/bin"
printf 'about this system\n' > "$work/root/readme"
printf 'welcome\n' > "$work/root/etc/motd"
ln -s motd "$work/root/etc/rc"
printf '#!/bin/sh\n' > "$work/root/bin/tool"
chmod 755 "$work/root/bin/tool"
printf 'an added file\n' > "$work/added"
"$repo/tools/mkbootfs" -o "$work/boot.img" --mtime 1234567890 --add bin/added="$work/added" \
    --dir tmp=1777 --dir var/empty "$work/root"

# FAT volumes for the FAT driver's test: empty ones from mkfs.fat, the third with clusters of
# 16 KB that do not begin where the block cache's pieces do, two from Pimix's own mkfs.fat,
# and a card from the simulator's tool that has files on it. Without dosfstools that test is
# left out; without the tool, the part of it that reads the card is.
PATH=$PATH:/usr/sbin:/sbin
mkcard=${PICOCALC_MKCARD:-$(dirname "${PICOCALC_SIM:-$repo/../picocalc_sim/build/picocalc-sim}")/tools/mkcard/picocalc-sim-mkcard}
fat=0
if command -v mkfs.fat > /dev/null && command -v fsck.fat > /dev/null; then
    fat=1
    mkfs.fat -F 16 -s 4 -C "$work/fat16.img" 10240 > /dev/null
    mkfs.fat -F 32 -s 1 -C "$work/fat32.img" 36000 > /dev/null
    mkfs.fat -F 16 -s 32 -a -R 3 -C "$work/fat16big.img" 70000 > /dev/null
    ${CC:-cc} -std=c11 -D_XOPEN_SOURCE=700 -Wall -Wextra -g -O1 -fsanitize=address,undefined \
        -fno-sanitize-recover=undefined -o "$work/mkfs.fat" "$repo/user/bin/mkfs.fat.c"
    ${CC:-cc} -std=c11 -D_XOPEN_SOURCE=700 -Wall -Wextra -g -O1 -fsanitize=address,undefined \
        -fno-sanitize-recover=undefined -o "$work/own-fsck.fat" "$repo/user/bin/fsck.fat.c"
    truncate -s 6M "$work/own16.img"
    truncate -s 40M "$work/own32.img"
    "$work/mkfs.fat" "$work/own16.img" > /dev/null
    "$work/mkfs.fat" -n 'PIMIX CARD' "$work/own32.img" > /dev/null
    if [ -x "$mkcard" ]; then
        mkdir -p "$work/card/sub"
        printf 'hello\n' > "$work/card/hello.txt"
        printf 'long\n' > "$work/card/A long file name.text"
        printf 'x\n' > "$work/card/sub/inner.c"
        python3 -c 'import sys; sys.stdout.buffer.write(bytes((i * 131 + (i >> 8) * 7 + 4) & 255 for i in range(200000)))' \
            > "$work/card/sub/pattern.bin"
        "$mkcard" "$work/card.img" -s 64 "$work/card" > /dev/null
    fi
else
    echo "fat: left out, since mkfs.fat and fsck.fat (dosfstools) are not installed"
fi

# Each test is listed with the kernel sources it needs; one with @ is a source of the tests'. After a
# colon come the parts it can be run in, if any. Each is given the boot archive and a directory to keep
# files in. As many run at the same time as there are processors, each with its output kept
# until the ones before it are done.
while read -r name sources; do
    if [ "$name" = test_fat ] && [ $fat = 0 ]; then
        continue
    fi
    paths=""
    parts=all
    for source in $sources; do
        case $source in
        :*) parts=$(echo "${source#:}" | tr , ' ') ;;
        @*) paths="$paths $here/${source#@}" ;;
        *) paths="$paths $repo/kernel/$source" ;;
        esac
    done
    echo "${CC:-cc} $flags -o $work/$name $here/$name.c $here/stubs.c $paths > $work/$name.log 2>&1" > "$work/$name.build"
    for part in $parts; do
        run=$name-$part
        if [ "$part" = all ]; then
            args="$work"
        else
            mkdir "$work/$run"
            args="$work/$run $part"
        fi
        echo "cat $work/$name.log; $work/$name $work/boot.img $args && : > $work/$run.ok" > "$work/$run.run"
        names="$names $run"
    done
done <<LIST
test_heap core/heap.c
test_pmem core/pmem.c
test_timer core/timer.c
test_vfs @fs_stubs.c core/pmem.c fs/vfs.c fs/tmpfs.c fs/dev.c fs/logdev.c fs/pipe.c fs/bootfs.c block/block.c block/bcache.c
test_block @fs_stubs.c core/pmem.c fs/vfs.c fs/tmpfs.c fs/dev.c fs/pipe.c block/block.c block/bcache.c
test_ext2 :ext2,reading,journal,written1,written2,changing,cuts1,cuts2,failing,hurt @fs_stubs.c core/pmem.c fs/vfs.c fs/tmpfs.c fs/dev.c fs/pipe.c block/block.c block/bcache.c core/crc.c fs/journal.c fs/txn.c fs/ext2.c
test_fat @fs_stubs.c core/pmem.c fs/vfs.c fs/tmpfs.c fs/dev.c fs/pipe.c fs/fat.c block/block.c block/bcache.c
test_tty tty/tty.c
LIST
jobs=$(getconf _NPROCESSORS_ONLN 2> /dev/null || echo 2)
printf '%s\n' "$work"/*.build | xargs -n 1 -P "$jobs" sh || status=1
printf '%s\n' "$work"/*.run | xargs -n 1 -P "$jobs" sh -c 'sh "$0" > "${0%.run}.out" 2>&1' || status=1
for name in $names; do
    cat "$work/$name.out"
    [ -e "$work/$name.ok" ] || status=1
done
exit $status
