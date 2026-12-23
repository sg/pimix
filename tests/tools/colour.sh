#!/bin/sh
# Builds ls and grep for this machine and checks the colours they write with --color.
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SBASE=$ROOT/third_party/sbase
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

for tool in ls grep; do
    ${CC:-cc} -std=c99 -D_GNU_SOURCE -w -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        -I"$SBASE" -o "$WORK/$tool" "$SBASE/$tool.c" "$ROOT/user/sbase/colour.c" \
        "$SBASE"/libutil/*.c "$SBASE"/libutf/*.c
done
LS=$WORK/ls
GREP=$WORK/grep
# what is allocated once and kept to the end is not of interest
export ASAN_OPTIONS=detect_leaks=0
failed=0

# check NAME WANTED COMMAND...: compares what a command writes, with ^ for the escape character
check() {
    name=$1 wanted=$2
    shift 2
    got=$("$@" 2>&1 | tr '\033' '^') || true
    if [ "$got" = "$wanted" ]; then
        echo "$name: ok"
    else
        printf '%s: FAILED\n--- wanted\n%s\n--- got\n%s\n' "$name" "$wanted" "$got"
        failed=1
    fi
}

mkdir "$WORK/d" "$WORK/d/dir"
cd "$WORK/d"
echo text > file
echo text > prog
chmod 755 prog
ln -s dir link
ln -s nowhere lost
mkfifo pipe
check "ls, each kind" "^[1;34mdir^[m
file
^[1;36mlink^[m
^[1;36mlost^[m
^[1;33mpipe^[m
^[1;32mprog^[m" "$LS" --color
check "ls -F" "^[1;34mdir^[m/
file
^[1;36mlink^[m@
^[1;36mlost^[m@
^[1;33mpipe^[m|
^[1;32mprog^[m*" "$LS" -F --color=always
check "ls -l of a link" " ^[1;36mlink^[m -> ^[1;34mdir^[m" sh -c "'$LS' --color -ld link | sed 's/^.*:[0-9][0-9]//'"
check "ls to a pipe" "dir
file
link
lost
pipe
prog" "$LS" --color=auto
check "ls --color=never" "file" "$LS" --color=never file
check "ls of a wrong option" "usage" sh -c "'$LS' --colon 2>&1 | cut -c1-5"

cd "$WORK"
printf 'foo bar foo\nnothing\nFoo food\naab\n' > t
check "grep, every match" "^[1;31mfoo^[m bar ^[1;31mfoo^[m
Foo ^[1;31mfoo^[md" "$GREP" --color foo t
check "grep at the start only" "^[1;31mfoo^[m bar foo" "$GREP" --color '^foo' t
check "grep -F -i" "^[1;31mfoo^[m bar ^[1;31mfoo^[m
^[1;31mFoo^[m ^[1;31mfoo^[md" "$GREP" --color -F -i foo t
check "grep -w" "^[1;31mfoo^[m bar ^[1;31mfoo^[m" "$GREP" --color -w foo t
check "grep, the longest of two" "Foo ^[1;31mfood^[m" "$GREP" --color -e food -e ood t
check "grep, matches of nothing between others" "f^[1;31moo^[m bar f^[1;31moo^[m" sh -c "'$GREP' --color 'o*' t | head -n 1"
check "grep -v" "nothing
aab" "$GREP" --color -v -i foo t
check "grep -H -n" "^[35mt^[36m:^[m^[1;31mnothing^[m" "$GREP" --color -H nothing t
check "grep -n" "^[32m2^[36m:^[m^[1;31mnothing^[m" "$GREP" --color -n nothing t
check "grep -l" "^[35mt^[m" "$GREP" --color -l nothing t
check "grep -c" "^[35mt^[36m:^[m2" "$GREP" --color -c -H foo t
check "grep to a pipe" "nothing" "$GREP" --color=auto noth t
check "grep x*" "aab" sh -c "'$GREP' --color 'x*' t | tail -n 1"
exit $failed
