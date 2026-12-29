#!/bin/sh
# Builds Pimix's malloc for this machine, with the undefined-behaviour sanitizer on, and checks it
# with malloc.c.
#
#   tests/tools/malloc.sh
repo=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -Wno-unused-result -Wno-alloc-size-larger-than -g -O2 -fsanitize=undefined -fno-sanitize-recover=undefined \
    -fno-strict-aliasing -o "$work/malloc" "$repo/tests/tools/malloc.c" && "$work/malloc"
