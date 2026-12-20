# Options, mistakes in scripts and the ways a shell is started.
SH=sh
$SH -c 'echo $0 $1 $2 $#' zero one two
$SH -c 'echo "$@"' x "a b" c
echo 'echo from-stdin; cat; echo after-cat' | $SH
printf 'read a\nhello\necho "got $a"\n' | $SH
echo 'echo $1 $2' > ${TMPDIR:-/tmp}/shscript.$$; $SH ${TMPDIR:-/tmp}/shscript.$$ p q; rm ${TMPDIR:-/tmp}/shscript.$$
$SH -c 'exit 3'; echo $?
$SH -c 'false'; echo $?
$SH -c 'set -e; false; echo no'; echo $?
$SH -e -c 'true; false; echo no'; echo $?
$SH -c 'set -e; false || echo or-ok; if false; then :; fi; ! true; while false; do :; done; echo survived'
$SH -c 'set -e; f() { false; echo no; }; f; echo no'; echo $?
$SH -c 'set -e; f() { false; echo in-cond; }; if f; then echo yes; fi'
$SH -c 'set -e; (false; echo no); echo no'; echo $?
$SH -c 'set -e; x=$(false); echo no'; echo $?
$SH -c 'set -e; echo $(false) ok'
$SH -c 'set -e; false | true; echo pipe-ok'
$SH -c 'set -e; true | false; echo no'; echo $?
$SH -c 'set -u; echo $nope; echo no' 2>/dev/null; echo $?
$SH -c 'set -u; echo ${nope-fine} "$@" $*'
$SH -c 'echo ${nope?custom message}; echo no' 2>/dev/null; echo $?
$SH -c 'echo ${nope:?}; echo no' 2>/dev/null; echo $?
$SH -c 'if true; then echo' 2>/dev/null; echo $?
$SH -c 'echo )' 2>/dev/null; echo $?
$SH -c 'echo "unterminated' 2>/dev/null; echo $?
$SH -c 'for; do' 2>/dev/null; echo $?
$SH -c 'echo ok; exit; echo no'; echo $?
$SH -c 'false; exit'; echo $?
$SH -c 'f() { exit 6; }; f; echo no'; echo $?
$SH -c '(exit 6); echo $?'
$SH -c 'echo $(exit 6; echo no) $?'
$SH -c 'x=$(exit 6); echo $?'
$SH -c 'exit 300'; echo $?
$SH -c 'echo a; . /nonexistent; echo no' 2>/dev/null || echo failed
echo 'dotvar=set; return 4; echo no' > ${TMPDIR:-/tmp}/shdot.$$; $SH -c ". ${TMPDIR:-/tmp}/shdot.$$; echo \$? \$dotvar"; rm ${TMPDIR:-/tmp}/shdot.$$
$SH -c 'exec echo replaced; echo no'
$SH -c 'exec /nonexistent/x; echo no' 2>/dev/null; echo $?
$SH -c 'exec > /dev/null; echo hidden; echo shown >&2' 2>&1
$SH -c 'echo "$-"' | grep -c e
$SH -e -c 'echo "$-"' | grep -c e
$SH -c 'a=1; f() { echo $a $1; }; (f sub); echo $(f cmd); f pipe | cat; { f bg & }; wait' arg
$SH -c 'x=1; readonly y=2; export z=3; (echo $x $y $z; y=4) 2>/dev/null; echo $?'
$SH -c "v='it'\"'\"'s \"q\" \$ \` *'; (echo \"\$v\"); echo \"\$(echo \"\$v\")\""
$SH -c 'v="line1
line2"; (echo "$v"); f() { echo "multi
line"; }; (f)'
$SH -c 'set -- "a b" "c  d" ""; (echo $# "$1" "$2" "[$3]"); echo "$(echo $# "$2")"'
$SH -c 'false; (echo $?); true; echo "$(echo $?)"'
$SH -c 'sleep 0 & (echo $! | grep -c .) ; echo $$ > ${TMPDIR:-/tmp}/shpid.$$; (echo $$) | cmp -s - ${TMPDIR:-/tmp}/shpid.$$ && echo same-pid; rm ${TMPDIR:-/tmp}/shpid.$$'
$SH -c 'f() { g() { echo inner; }; }; f; g; (g)'
$SH -c 'f() { echo one; }; f() { echo two; }; f; unset -f f; f' 2>/dev/null; echo $?
$SH -c 'f() { f() { echo redefined; }; echo first; }; f; f'
$SH -c 'i=0; f() { i=$((i+1)); [ $i -lt 50 ] && f; }; f; echo $i'
$SH -c 'case x in x) echo a;; esac; case y in x) echo no;; esac; echo $?; case "" in "") echo empty;; esac; case a in [a-c]) echo range;; esac; case ab in a*) echo star;; esac; case "*" in "*") echo lit;; esac; case x in "*") echo no;; *) echo unq;; esac'
$SH -c 'if false; then :; fi; echo $?; while false; do :; done; echo $?; for i in; do :; done; echo $?; f() { :; }; f; echo $?'
$SH -c 'true && false || echo chain; false && echo no; echo $?; true || echo no; echo $?'
$SH -c 'echo a;echo b ; echo c&wait;echo d'
$SH -c '
# comment line
echo after-comment # trailing comment
echo "not # a comment" not#comment
'
$SH -c 'echo line1 \
continued; echo "dq \
continued"'
$SH -c 'echo ${#} $#; set a b; echo ${#} ${#1}; x=abc; echo ${#x}; echo ${x#a} ${x##*b} ${x%c} ${x%%b*}'
$SH -c 'a=b; b=c; eval echo \$$a; eval "echo \${$a}"'
$SH -c 'echo {a,b} {} } { ; { echo brace; }'
$SH -c 'if [ -t 0 ]; then echo tty; else echo notty; fi' < /dev/null
$SH -c 'echo $((1/0))' 2>/dev/null; echo $?
$SH -c 'ech() { echo "f:$*"; }; ech a b; command echo a b'
$SH -c 'true; f() { return; }; false; f; echo $?'
$SH -c 'while :; do while :; do break 2; done; echo no; done; echo out'
$SH -c 'for i in 1 2 3; do case $i in 2) continue;; esac; echo $i; done'
$SH -c 'break; continue; echo no-loop-ok' 2>/dev/null
