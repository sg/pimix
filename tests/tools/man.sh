#!/bin/sh
# Builds man and more as programs for this machine, with the address and undefined-behaviour
# sanitizers on, and tries them: every page there is must format without a complaint and fit
# the width, the sample pages in mdoc and in man(7) must come out as tests/tools/man/sample.txt
# and old.txt say, pages must be found as man(1) says, and more is driven through a
# pseudo-terminal by pager.py.
#
#   tests/tools/man.sh
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

flags="-std=gnu11 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"
${CC:-cc} $flags -o "$work/man" "$repo/user/bin/man.c" || exit 1
# as it is where there is little memory
${CC:-cc} $flags -DTEXT_MOST=1024 -o "$work/man-small" "$repo/user/bin/man.c" || exit 1
${CC:-cc} $flags -o "$work/more" "$repo/user/bin/more.c" || exit 1
man="$work/man"
status=0

pass()
{
    echo "$1: ok"
}

# the reason is shown under the line for the case
fail()
{
    echo "$1: FAILED"
    echo "    $2"
    status=1
}

# every page, at the screen's width and at a terminal's
complaints=
for page in "$repo"/third_party/sbase/*.1 "$repo"/user/man/man*/*.[0-9]; do
    for columns in 53 80; do
        if ! COLUMNS=$columns "$man" -W -l "$page" > "$work/out" 2> "$work/err" || [ -s "$work/err" ]; then
            complaints="$complaints $(basename "$page")@$columns"
        fi
        if ! COLUMNS=$columns "$work/man-small" -W -l "$page" 2>&1 | cmp -s - "$work/out"; then
            complaints="$complaints $(basename "$page")@$columns(small)"
        fi
        # Wider than the width only for a word that cannot be broken, or in what is shown as
        # it was written, which is taken out of the page before it is looked at.
        sed -e '/^\.Bd.*-\(literal\|unfilled\)/,/^\.Ed/d' -e '/^\.Dl/d' "$page" > "$work/page"
        COLUMNS=$columns "$man" -l "$work/page" > "$work/out" 2>&1
        if awk -v w=$((columns - 1)) 'length > w && !/^ *[^ ]+$/ { bad = 1 } END { exit !bad }' "$work/out"; then
            complaints="$complaints $(basename "$page")@$columns(wide)"
        fi
    done
done
if [ -z "$complaints" ]; then pass "man every page"; else fail "man every page" "$complaints"; fi

for sample in sample old; do
    COLUMNS=53 "$man" -W -l "$here/man/$sample.1" > "$work/out" 2> "$work/err"
    if diff -u "$here/man/$sample.txt" "$work/out" > "$work/diff" && ! [ -s "$work/err" ]; then
        pass "man $sample"
    else
        fail "man $sample" "$(cat "$work/err" "$work/diff")"
    fi
done

# a paragraph written as one line, longer than is read at a time, comes out as any other
words=$(seq -f 'word%g and .Nm \fBbold\fP text' 1 900)
{ printf '.TH LONG 1\n.SH NAME\nlong \\- lines\n.SH DESCRIPTION\n'; echo "$words" | tr '\n' ' '; echo; } > "$work/long.1"
{ printf '.TH LONG 1\n.SH NAME\nlong \\- lines\n.SH DESCRIPTION\n'; echo "$words"; } > "$work/short.1"
"$man" -l "$work/short.1" > "$work/wanted"
for program in "$man" "$work/man-small"; do
    if "$program" -W -l "$work/long.1" 2>&1 | cmp -s - "$work/wanted" && [ "$(grep -c word900 "$work/wanted")" = 1 ]; then
        pass "man long line ($(basename "$program"))"
    else
        fail "man long line ($(basename "$program"))" "it differs from the same text in short lines"
    fi
done

# finding pages: by file, by a name in the NAME section, by section, and by word
pages="$work/pages"
mkdir -p "$pages/man1" "$pages/man8"
printf '.Dd x\n.Dt ALPHA 1\n.Os\n.Sh NAME\n.Nm alpha\n.Nd the first letter\n' > "$pages/man1/alpha.1"
printf '.Dd x\n.Dt BETA 8\n.Os\n.Sh NAME\n.Nm beta ,\n.Nm gamma\n.Nd letters for the network\n' > "$pages/man8/beta.8"
printf '.Dd x\n.Dt ALPHA 8\n.Os\n.Sh NAME\n.Nm alpha\n.Nd the first letter, in 8\n' > "$pages/man8/alpha.8"
# in man(7), and another file that is only that one
printf '.TH IOTA 1\n.SH NAME\niota, \\fBkappa\\fP \\- Greek letters\n.SH DESCRIPTION\nText.\n' > "$pages/man1/iota.1"
printf '.so man1/iota.1\n' > "$pages/man1/lambda.1"
# a description longer than any line man -k writes
{ printf '.TH ETA 1\n.SH NAME\neta \\- long'; for i in $(seq 200); do printf ' \\fIword\\fP'; done; printf '\n'; } > "$pages/man1/eta.1"
export MANPATH="$work/nowhere:$pages"
check()
{
    if [ "$2" = "$3" ]; then pass "$1"; else fail "$1" "wanted \"$2\", got \"$3\""; fi
}
check "man -w" "$pages/man1/alpha.1" "$("$man" -w alpha)"
check "man -w section" "$pages/man8/alpha.8" "$("$man" -w 8 alpha)"
check "man -w another name" "$pages/man8/beta.8" "$("$man" -w gamma)"
check "man -k" "beta, gamma(8) - letters for the network" "$("$man" -k NETWORK)"
check "man -k two" "alpha(1) - the first letter
alpha(8) - the first letter, in 8" "$("$man" -k first)"
check "man none" "man: no page for delta
1" "$("$man" delta 2>&1; echo $?)"
check "man none in section" "man: no page for beta in section 1
1" "$("$man" 1 beta 2>&1; echo $?)"
check "man to a pipe" "ALPHA(1)" "$("$man" alpha | head -1 | cut -c1-8)"
check "man -w man(7)" "$pages/man1/iota.1" "$("$man" -w kappa)"
check "man -k man(7)" "iota, kappa(1) - Greek letters" "$("$man" -k greek)"
check "man .so" "$("$man" iota)" "$("$man" lambda)"
check "man -k long" "1" "$(timeout 10 "$man" -k long | wc -l)"
unset MANPATH

# more copies what it is given when it is not writing to a terminal
printf 'one\n\033[1mtwo\033[0m\nno newline at the end' > "$work/text"
if "$work/more" "$work/text" < /dev/null | cmp -s - "$work/text"; then
    pass "more to a pipe"
else
    fail "more to a pipe" "the output is not the input"
fi

if python3 "$here/pager.py" "$work/more" "$man" > "$work/pager.log" 2>&1; then
    pass "more keys"
else
    fail "more keys" "$(cat "$work/pager.log")"
fi
exit $status
