#!/bin/sh
# Builds irc as a program for this machine, with the address and undefined-behaviour sanitizers on,
# and has irc.py drive it through a pseudo-terminal, against a server of its own.
#
#   tests/tools/irc.sh [TEST...]
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

flags="-std=gnu11 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"
${CC:-cc} $flags -o "$work/irc" "$repo/user/bin/irc.c" || exit 1
# all at once, as they spend their time waiting for the screen to be drawn
tests=${*:-$(sed -n 's/^    def \(test_[a-z_]*\).*/\1/p' "$here/irc.py")}
for test in $tests; do
    { python3 "$here/irc.py" "$work/irc" "IrcTest.$test" > "$work/$test.log" 2>&1 || : > "$work/$test.failed"; } &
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
exit $status
