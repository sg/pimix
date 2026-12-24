#!/bin/sh
# Builds the utilities of sbase for Pimix with pimix-cc, into the directory given.
#
#   user/sbase/build.sh OUTPUT_DIRECTORY
#
# The programs come out in OUTPUT_DIRECTORY/bin, stripped. PIMIX_SYSROOT says where the Pimix C
# library is, as it does for pimix-cc.
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC=$ROOT/third_party/sbase
OUT=$1
JOBS=$(nproc 2>/dev/null || echo 4)

if [ -z "$OUT" ]; then
    echo "usage: $0 OUTPUT_DIRECTORY" >&2
    exit 1
fi
if [ ! -f "$SRC/libutil/eprintf.c" ]; then
    echo "$0: no sbase in $SRC; run third_party/fetch.sh" >&2
    exit 1
fi

# Left out, and what each is waiting for:
#   nice renice            priorities that a program can set
#   tftp                   the network
#   chroot flock           system calls Pimix does not have
#   cron                   a table of what to run and when
#   getconf                a header that sbase's own Makefile generates
#   bc                     its own build step, which makes its parser with yacc
TOOLS="basename cal cat chgrp chmod chown cksum cmp cols comm cp cut date dc dd dirname du echo
    ed env expand expr false find fold grep head hostname join kill link ln logger logname ls
    mkdir mkfifo mknod mktemp mv nl nohup od paste pathchk printenv printf pwd readlink rev rm
    rmdir sed seq setsid sleep sort split sponge strings sync tail tar tee test time touch tr true tsort
    tty uname unexpand uniq unlink uudecode uuencode wc which whoami xargs xinstall yes"
# One program with a link for each of these: user/sbase/sums.c
SUMS="md5sum sha1sum sha224sum sha256sum sha384sum sha512sum sha512-224sum sha512-256sum"
# These start another program in a child that does nothing else first, which is all that a
# child made by vfork() may do.
VFORK="find setsid tar time xargs"

mkdir -p "$OUT/obj" "$OUT/elf" "$OUT/bin" "$OUT/log"
export SRC OUT VFORK
export CC="$ROOT/tools/pimix-cc"
export CFLAGS="-Os -std=c99 -D_DEFAULT_SOURCE -D_BSD_SOURCE -D_XOPEN_SOURCE=700 -D_NETBSD_SOURCE
    -D_FILE_OFFSET_BITS=64 -DPREFIX=\"/usr\" -I$SRC"

# what a compiler says is kept, and shown only if it failed
run() {
    xargs -P "$JOBS" -n 1 sh -c '
        if ! sh -c "$0" "$1" > "$OUT/log/$(basename "$1").log" 2>&1; then
            cat "$OUT/log/$(basename "$1").log" >&2
            exit 255
        fi' "$1"
}

ls "$SRC"/libutil/*.c "$SRC"/libutf/*.c "$ROOT/user/sbase/colour.c" | run '
    name=$(basename "$(dirname "$0")")_$(basename "$0" .c)
    $CC $CFLAGS -c -o "$OUT/obj/$name.o" "$0"'
rm -f "$OUT/libsbase.a"
arm-none-eabi-ar rcs "$OUT/libsbase.a" "$OUT"/obj/*.o

echo $TOOLS | tr " " "\n" | run '
    case " $VFORK " in *" $0 "*) extra=-Dfork=vfork ;; *) extra= ;; esac
    $CC $CFLAGS $extra -o "$OUT/elf/$0" "$SRC/$0.c" "$OUT/libsbase.a" &&
        arm-none-eabi-strip -o "$OUT/bin/$0" "$OUT/elf/$0"'

mkdir -p "$OUT/sums"
echo $SUMS | tr " " "\n" | run '
    $CC $CFLAGS -Dmain="$(echo "$0" | tr - _)_main" -c -o "$OUT/sums/$0.o" "$SRC/$0.c"'
$CC $CFLAGS -o "$OUT/elf/md5sum" "$ROOT/user/sbase/sums.c" "$OUT"/sums/*.o "$OUT/libsbase.a"
for sum in $SUMS; do
    ln -sf md5sum "$OUT/bin/$sum"
done
rm -f "$OUT/bin/md5sum"
arm-none-eabi-strip -o "$OUT/bin/md5sum" "$OUT/elf/md5sum"

# make is of several files and needs nothing of libsbase; its child, made by vfork(), sets
# signals and its mask before it runs the command, which on Pimix touches only the child.
$CC $CFLAGS -Dfork=vfork -o "$OUT/elf/make" "$SRC"/make/*.c &&
    arm-none-eabi-strip -o "$OUT/bin/make" "$OUT/elf/make"

echo "sbase: $(($(echo $TOOLS $SUMS | wc -w) + 1)) programs in $OUT/bin"
