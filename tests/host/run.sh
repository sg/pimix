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
flags="$flags -DPIMIX_HOST_TEST -I$repo/kernel -I$here"
status=0

# each test is listed with the kernel sources it needs
while read -r name sources; do
    paths=""
    for source in $sources; do
        paths="$paths $repo/kernel/$source"
    done
    ${CC:-cc} $flags -o "$work/$name" "$here/$name.c" "$here/stubs.c" $paths
    "$work/$name" || status=1
done <<LIST
test_heap core/heap.c
test_pmem core/pmem.c
test_timer core/timer.c
LIST
exit $status
