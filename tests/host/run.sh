#!/bin/sh
# Builds the parts of the kernel that do not touch hardware as programs for this machine,
# with the address and undefined-behaviour sanitizers on, and runs their tests.
#
#   tests/host/run.sh
set -e
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

flags="-std=c11 -Wall -Wextra -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"
flags="$flags -D_DEFAULT_SOURCE -DPIMIX_HOST_TEST -I$repo/kernel -I$repo/include -I$here"
status=0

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

# each test is listed with the kernel sources it needs; one with @ is a source of the tests'.
# Each is given the boot archive and a directory to keep files of its own in.
while read -r name sources; do
    paths=""
    for source in $sources; do
        case $source in
        @*) paths="$paths $here/${source#@}" ;;
        *) paths="$paths $repo/kernel/$source" ;;
        esac
    done
    ${CC:-cc} $flags -o "$work/$name" "$here/$name.c" "$here/stubs.c" $paths
    "$work/$name" "$work/boot.img" "$work" || status=1
done <<LIST
test_heap core/heap.c
test_pmem core/pmem.c
test_timer core/timer.c
test_vfs @fs_stubs.c core/pmem.c fs/vfs.c fs/tmpfs.c fs/dev.c fs/pipe.c fs/bootfs.c block/block.c block/bcache.c
test_block @fs_stubs.c core/pmem.c fs/vfs.c fs/tmpfs.c fs/dev.c fs/pipe.c block/block.c block/bcache.c
test_ext2 @fs_stubs.c core/pmem.c fs/vfs.c fs/tmpfs.c fs/dev.c fs/pipe.c block/block.c block/bcache.c fs/ext2.c
test_tty tty/tty.c
LIST
exit $status
