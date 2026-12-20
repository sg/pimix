# What this shell does that a strictly POSIX one need not, and how it finds and starts programs.
d=${TMPDIR:-/tmp}/shmore.$$; mkdir $d && cd $d || exit 1

# the last command of a pipeline runs in the shell itself
echo piped | read v; echo "[$v]"
printf '1\n2\n3\n' | while read n; do total=$((${total:-0}+n)); done; echo $total
up() { tr a-z A-Z; }; echo middle | up | cat; up < /dev/null | cat; echo first | cat | up

# arithmetic beyond the minimum
i=1; echo $((i++)) $i $((++i)) $i $((i--)) $((--i)) $i
echo $((i*=3)) $((i-=1)) $((i/=2)) $((i%=2)) $((i<<=3)) $((i|=1)) $((i&=5)) $((i^=7))
echo $((1 ? 2 : 3)) $((0 ? 2 : 3)) $((1 > 2 ? 10 : 20)) $((2 > 1 && 3 > 2 || 0))
echo $((-7/2)) $((-7%2)) $((1<<31)) $((0xff)) $((017)) $((1000000*1000000))
a=5; b=a; echo $((b+1)) $((a == 5)) $((a <= 4)) $((a >= 5)) $((!a)) $((~0))

# variables of a function's own
x=outer; y=kept
f() { local x=inner y; echo "$x [${y-unset}]"; y=changed; g; }
g() { echo "g sees $x"; x=by-g; }
f; echo "$x $y"
count() { local n=$1; [ $n -gt 0 ] && count $((n-1)); echo -n "$n "; }; count 5; echo
local z=1 2>/dev/null || echo not-in-a-function

# finding and starting programs
printf '#!/bin/sh\necho "script $1"\n' > with-line; printf 'echo "plain $1 $#"\n' > plain
chmod +x with-line plain; : > not-allowed
./with-line a; ./plain b c
PATH=$d:$PATH; with-line path; plain path
./not-allowed 2>/dev/null; echo $?
./missing 2>/dev/null; echo $?
no-such-command 2>/dev/null; echo $?
V=given sh -c 'echo "$V"'; echo "[${V-unset}]"
V=given env | grep -c '^V=given$'
export E=one; sh -c 'echo $E'; E=two; sh -c 'echo $E'; E=three sh -c 'echo $E'; sh -c 'echo $E'
unset E; sh -c 'echo "[${E-unset}]"'
export N; echo "[${N-unset}]"; sh -c 'echo "[${N-unset}]"'; (echo "[${N-unset}]"); N=now; sh -c 'echo "[$N]"'
unset N; export N; (N=sub; sh -c 'echo "[$N]"'); export -p | grep -c '^export N$'
readonly R; echo "[${R-unset}]"; (R=1; echo no) 2>/dev/null; echo $?
command -v with-line | grep -c with-line; command -v cd; command -v no-such-command || echo none
type cd up with-line | sed "s|$d|DIR|"

# more than a pipe holds at once
x=$(seq 1 3000); echo ${#x}
seq 1 3000 | { n=0; while read l; do n=$((n+1)); done; echo $n; }
long=$(seq 1 500 | tr '\n' ' '); cat <<E | wc -c | tr -d ' '
$long
$long
E
echo x | cat | cat | cat | cat | cat | cat | cat | cat | cat | cat

# nesting
if true; then for i in 1 2; do case $i in 1) while true; do echo "deep $i"; break; done;; *) ( echo "sub $i" );; esac; done; fi
echo "$(echo "$(echo "$(echo "$(echo "$(echo five)")")")")"
( ( ( echo three-deep ) ) )
f() { g() { h() { echo "h $1"; }; h "$1"; }; g "$1"; }; f nested

# many commands left running, and their statuses
for i in 1 2 3 4 5; do (exit $i) & eval "p$i=$!"; done
wait $p3; echo $?; wait $p5; echo $?; wait $p1; echo $?; wait; echo $?
sleep 0 & sleep 0 & sleep 0 & wait; echo all-done

# descriptors
exec 5>&1; echo to-five >&5; exec 5>&-
{ echo out; echo err >&2; } 2>&1 | sort
echo closed >&- 2>/dev/null; echo $?
exec 6< with-line; read first <&6; exec 6<&-; echo "$first"
cat 0<&- 2>/dev/null; echo $?

cd /; rm -r $d; echo done
