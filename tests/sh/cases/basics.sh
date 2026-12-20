# Variables, quoting, the control structures and functions.
a=1 b="two words" c='single $a'
echo $a "$b" $b '$c' "$c"
echo "a${a}b" ${b#two } ${b%words} ${#b} ${unset_var:-default} ${a:+set} ${unset_var:+set}
unset a; echo "[${a-none}]" "[${a:=assigned}]" "[$a]"
set -- one "two three" four
echo $# "$1" "$2" "$3"
for x in "$@"; do echo "<$x>"; done
for x in $*; do echo "<$x>"; done
for x in "$*"; do echo "<$x>"; done
IFS=:; echo "$*"; v="a:b::c"; for x in $v; do echo "[$x]"; done; unset IFS
shift; echo $# $1
echo $((1+2*3)) $(( (1+2)*3 )) $((10/3)) $((10%3)) $((1<<4)) $((5>3 && 2>1)) $((x=7)) $((x+1))
i=0; while [ $i -lt 3 ]; do echo i=$i; i=$((i+1)); done
until [ $i -le 0 ]; do i=$((i-1)); done; echo $i
if false; then echo no; elif true; then echo elif; else echo no; fi
case foo.c in *.h) echo h;; *.c|*.s) echo c;; *) echo other;; esac
case "a b" in "a b") echo quoted;; esac
f() { echo "f got $# args: $1 $2"; return 3; }
f x y; echo status=$?
g() { local_var=in; echo $(f 1 2); }
g; echo $local_var
echo one; echo two | tr a-z A-Z; echo three >&2
true && echo and; false || echo or; ! false && echo not
echo "nested $(echo "inner $(echo deep)")" `echo back`
x=$(false); echo $?
x=5 sh_var_test=1; echo $x
cat <<END
heredoc $x $((x+1))
  indented \$x
END
cat <<'END'
literal $x
END
cat <<-END
	tabs stripped
	END
{ echo group1; echo group2; } | wc -l | tr -d ' '
(x=inner; echo $x); echo $x
(exit 4); echo $?
echo a b c | while read p q; do echo "$p|$q"; done
echo "x y z" | { read a b; echo "$b"; }
printf '%s\n' 1 2 3 | (sum=0; while read n; do sum=$((sum+n)); done; echo $sum)
for i in 1 2 3; do for j in a b; do [ $j = b ] && continue 2; [ $i = 3 ] && break 2; echo $i$j; done; done
echo "$(printf 'trailing\n\n\n')x"
v='*'; echo "$v"
e=''; set -- $e; echo $#; set -- "$e"; echo $#; set -- "$@"; echo $#
set --; echo $# "$@" end
echo ${HOME:+home set}
readonly r=1; echo $r
export E=exported; sh -c 'echo $E' 2>/dev/null || true
eval 'echo eval $x'
echo \$x \\ \"q\" 'it'"'"'s'
t=`echo a; echo b`; echo "$t"
type echo >/dev/null && echo type ok
[ -d / ] && [ ! -f / ] && [ abc = abc ] && [ 3 -gt 2 ] && test -n x && echo tests ok
echo done
