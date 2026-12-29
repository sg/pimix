#!/bin/sh
# Builds vi as a program for this machine, with the address and undefined-behaviour sanitizers on,
# and has vi.py drive it through a pseudo-terminal. If there is a vim, vi_and_vim.py then compares
# what the two make of the same keys, which is to agree but for a few in a hundred: vim has ways
# that are not copied, such as where some undos leave the cursor.
#
#   tests/tools/vi.sh [TEST...]
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

flags="-std=gnu11 -Wall -Wextra -Werror -Wno-unused-result -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"
${CC:-cc} $flags -o "$work/vi" "$repo"/user/vi/*.c || exit 1
ln -s vi "$work/view"
# all at once, as they spend their time waiting for the screen to be drawn
tests=${*:-$(sed -n 's/^    def \(test_[a-z_]*\).*/\1/p' "$here/vi.py")}
for test in $tests; do
    { python3 "$here/vi.py" "$work/vi" "ViTest.$test" > "$work/$test.log" 2>&1 || : > "$work/$test.failed"; } &
done
wait
status=0
for test in $tests; do
    if [ -e "$work/$test.failed" ]; then
        cat "$work/$test.log"
        echo "$test: FAILED"
        status=1
    else
        echo "$test: ok"
    fi
done
if [ $# = 0 ] && command -v vim > /dev/null; then
    if python3 "$here/vi_and_vim.py" "$work/vi" -n 150 --least 97 > "$work/vim.log"; then
        echo "the same keys in vim: ok"
    else
        cat "$work/vim.log"
        echo "the same keys in vim: FAILED"
        status=1
    fi
fi
exit $status
