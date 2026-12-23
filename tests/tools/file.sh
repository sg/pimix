#!/bin/sh
# Builds file for this machine and gives it files of each kind it knows, whole and damaged.
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined \
    -fno-sanitize-recover=undefined -o "$WORK/file" "$ROOT/user/bin/file.c"
python3 "$ROOT/tests/tools/filekinds.py" "$WORK/file" "$ROOT"
