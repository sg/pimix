#!/bin/sh
# Builds the shell for this machine with the sanitizers on and runs each script in cases/,
# comparing what it prints with the .out file beside it.
#
#   tests/sh/run.sh [CASE...]      run all the cases, or the ones given by name
#   tests/sh/run.sh --keep ...     write what each case prints to its .out file instead
set -e

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

keep=
if [ "$1" = --keep ]; then
    keep=1
    shift
fi

mkdir "$WORK/bin" "$WORK/tmp"
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -o "$WORK/bin/sh" "$ROOT"/user/sh/*.c

# the cases start more shells with "sh", which has to be this one
PATH=$WORK/bin:$PATH
TMPDIR=$WORK/tmp
HOME=/root
export PATH TMPDIR HOME
unset ENV IFS

failed=0
cd "$HERE/cases"
for script in ${*:-*.sh}; do
    name=${script%.sh}
    if [ -n "$keep" ]; then
        sh "$name.sh" > "$name.out" 2>&1 < /dev/null || true
        echo "sh $name: written"
    elif sh "$name.sh" < /dev/null 2>&1 | diff -u "$name.out" - > "$WORK/diff"; then
        echo "sh $name: ok"
    else
        echo "sh $name: FAILED"
        cat "$WORK/diff"
        failed=1
    fi
done
exit $failed
