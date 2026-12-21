#!/bin/sh
# Builds ld and ar as programs for this machine, with the address and undefined-behaviour
# sanitizers on, and checks them: ar against GNU ar, and what ld writes against what the
# kernel's loader takes. ld must refuse damaged object files without a fault.
#
#   tests/tools/ld.sh
#
# LD_MUTATIONS=2000 tries that many damaged files instead of 300. Needs the Pimix C library
# that ./build.sh builds.
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
sysroot=${PIMIX_SYSROOT:-$repo/build/sysroot}
cc_pimix="$repo/tools/pimix-cc"
export PIMIX_SYSROOT=$sysroot

[ -f "$sysroot/lib/libpimix.a" ] || { echo "ld.sh: no Pimix C library in $sysroot; run ./build.sh"; exit 1; }

flags="-std=c11 -D_XOPEN_SOURCE=700 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined"
flags="$flags -fno-sanitize-recover=undefined"
${CC:-cc} $flags -o "$work/ld" "$repo/user/bin/ld.c" || exit 1
${CC:-cc} $flags -o "$work/ar" "$repo/user/bin/ar.c" || exit 1
# neither frees what it has read before it exits, which is not a leak worth reporting; a
# fault the sanitizers find must not pass for one of ld's own refusals
export ASAN_OPTIONS=detect_leaks=0:exitcode=99 UBSAN_OPTIONS=exitcode=98
status=0
cd "$work" || exit 1

fail() {
    echo "FAILED: $1"
    status=1
}

libgcc=$(arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -print-libgcc-file-name)
link() {
    ./ld "$@" "$sysroot/lib/crt0.o" -L"$sysroot/lib" -lpimix -lc "$libgcc"
}

# ar: the same files make the same archive as GNU ar's deterministic mode, whatever is done
mkdir members && (cd members && arm-none-eabi-ar x "$sysroot/lib/libpimix.a") || exit 1
set -- members/*.o
./ar rcs mine.a "$@" && arm-none-eabi-ar rcsD gnu.a "$@"
cmp -s mine.a gnu.a || fail "ar: an archive of libpimix's members differs from GNU ar's"
cp members/"$(ls members | head -n 1)" members/a_member_with_a_name_longer_than_sixteen.o
./ar r mine.a members/a_member_with_a_name_longer_than_sixteen.o &&
    arm-none-eabi-ar rD gnu.a members/a_member_with_a_name_longer_than_sixteen.o
cmp -s mine.a gnu.a || fail "ar: adding a member with a long name differs from GNU ar"
./ar d mine.a "$(basename "$2")" && arm-none-eabi-ar dD gnu.a "$(basename "$2")"
cmp -s mine.a gnu.a || fail "ar: removing a member differs from GNU ar"
[ "$(./ar t gnu.a)" = "$(arm-none-eabi-ar t gnu.a)" ] || fail "ar t lists another set of members than GNU ar"
mkdir out && (cd out && ../ar x ../gnu.a) &&
    for f in out/*; do cmp -s "$f" "members/${f#out/}" || fail "ar x: $f is not what went in"; done

# ld: programs laid out as the kernel takes them
cat > hello.c <<'EOF'
#include <stdio.h>
#include <stdlib.h>
static int ran;
static void constructor(void) __attribute__((constructor));
static void constructor(void) { ran = 1; }
static const char *const words[] = { "one", "two" };
int main(int argc, char **argv) { printf("%s %d\n", words[argc & 1], ran); return argv == NULL; }
EOF
"$cc_pimix" -Os -c -o hello.o hello.c || exit 1
link -o hello --memory 96K hello.o || fail "ld: hello does not link"
headers=$(arm-none-eabi-readelf -lh hello)
echo "$headers" | grep -q "DYN (Shared object file)" || fail "ld: hello is not a position-independent executable"
[ "$(echo "$headers" | grep -c '^ *LOAD')" = 2 ] || fail "ld: hello has other than two segments"
echo "$headers" | grep -q "^ *DYNAMIC" || fail "ld: hello has no dynamic segment"
[ "$("$repo/tools/chmem" hello | awk '{print $2}')" = 98304 ] || fail "ld: --memory did not set what chmem reads"
relocs=$(arm-none-eabi-readelf -r hello | awk '$3 ~ /^R_ARM_/ { print $1, $3 }')
echo "$relocs" | grep -qv ' R_ARM_RELATIVE$' && fail "ld: hello has relocations other than R_ARM_RELATIVE"
echo "$relocs" | grep -qv '^1' && fail "ld: hello has relocations outside its data"
[ -n "$(arm-none-eabi-nm -D hello 2>/dev/null)" ] && fail "ld: hello has dynamic symbols"

# what ld must refuse, and with what it must say
refused() {
    expected=$1
    shift
    said=$("$@" 2>&1)
    code=$?
    if [ $code != 1 ] || ! echo "$said" | grep -q "$expected"; then
        fail "ld: expected status 1 and \"$expected\", had $code and: $said"
    fi
}
printf 'int nowhere(void);\nint main(void) { return nowhere(); }\n' > missing.c
printf 'int twice = 1;\n' > twice.c
printf 'const char *text = "in the text";\nint main(void) { return text[0]; }\n' > fixed.c
"$cc_pimix" -c -o missing.o missing.c && "$cc_pimix" -c -o twice.o twice.c || exit 1
arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -c -o fixed.o fixed.c || exit 1
refused "nowhere is not defined anywhere" link -o x missing.o
refused "twice is defined in both" link -o x hello.o twice.o twice.o
refused "not an object file" link -o x hello.c
head -c 300 hello.o > short.o
refused "damaged" link -o x short.o
refused "no object files" ./ld -o x
refused "is not an option" ./ld -q hello.o
refused "there is no library nothing" link -o x hello.o -lnothing

# GCC without -fPIE puts the address of the string in the text, which the kernel cannot move
said=$(link -o x fixed.o 2>&1)
[ $? = 1 ] && echo "$said" | grep -q "in the text" || fail "ld: took a program with an address in its text: $said"

# damaged object files: each is refused or linked, never a fault
mutations=${LD_MUTATIONS:-300}
python3 - "$mutations" hello.o <<'EOF' || exit 1
import random, sys
count, path = int(sys.argv[1]), sys.argv[2]
data = open(path, "rb").read()
random.seed(1)
for i in range(count):
    b = bytearray(data)
    for _ in range(random.randint(1, 8)):
        at = random.randrange(len(b))
        b[at] = random.choice((0, 0xff, random.randrange(256), b[at] ^ (1 << random.randrange(8))))
    open(f"mutant{i}.o", "wb").write(b)
EOF
faults=0
i=0
while [ $i -lt "$mutations" ]; do
    link -o x "mutant$i.o" > /dev/null 2>&1
    code=$?
    if [ $code != 0 ] && [ $code != 1 ]; then
        faults=$((faults + 1))
        [ $faults = 1 ] && { echo "mutant $i:"; link -o x "mutant$i.o" 2>&1 | head -n 20; }
    fi
    i=$((i + 1))
done
[ $faults = 0 ] || fail "ld: $faults of $mutations damaged files ended in a fault"

[ $status = 0 ] && echo "ld.sh: ar matches GNU ar, ld's programs are laid out right, $mutations damaged files refused"
exit $status
