# Pipelines, subshells, command substitution and commands left running with &.
false | true; echo $?
true | false; echo $?
echo a | cat | cat | cat
exit_in_pipe() { echo x | exit 3; echo after=$?; }; exit_in_pipe
(exit 7) | cat; echo $?
echo lost | (read v; echo "sub:$v"); echo "[$v]"
echo kept | { read v; echo "group:$v"; }
x=outer; (x=inner; echo $x; exit 2); echo $x $?
f() { echo "fn:$1"; }; f a | tr a-z A-Z
( f sub ) | cat
v=$(f cmdsub; exit 5); echo "$v" $?
(sleep 0; echo bg1) & wait; echo waited
sleep 0 & p=$!; wait $p; echo $? "$([ -n "$p" ] && echo pid)"
(exit 9) & wait $!; echo $?
{ echo g1; echo g2; } &
wait
seq 1 200 | while read n; do :; done; echo loop-done
seq 1 5 | { sum=0; while read n; do sum=$((sum+n)); done; echo $sum; }
yes | head -n 2
echo "$(echo a; echo b; echo c | tr c C)"
a=$(echo one) b=$(echo two); echo $a $b
for i in $(seq 3); do echo "i$i"; done | sort -r
if echo cond | grep -q cond; then echo matched; fi
! echo neg | grep -q zzz && echo not-matched
(cd / && pwd); pwd | grep -c / 
sh_level() { ( ( echo deep ) ) }; sh_level
echo $(echo $(echo $(echo nested)))
echo "pre $(echo "a b" | tr ' ' '_') post"
set -- a b c; (shift; echo $#); echo $#
( set -- x; echo "$@" ); echo "$@"
r=$(set -- p q; echo $#); echo $r "$#"
exit 0 | cat; echo still-here
