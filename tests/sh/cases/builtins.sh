# The commands the shell carries out itself.
cd /tmp && pwd; cd - >/dev/null; cd /; echo $PWD $OLDPWD | wc -w | tr -d ' '
echo -n no-newline; echo
echo "a  b" 'c  d'
set -- 1 2 3 4 5; shift 2; echo "$@"
x=1; export x; unset x; echo "[${x-unset}]"
readonly ro=5; echo $ro
v=before; v=during true; echo $v
v=before; v=during eval 'echo $v'; echo $v
f() { echo "$v"; }; v=temp f; echo $v
unset -f f; f 2>/dev/null; echo $?
nosuchcommand 2>/dev/null; echo $?
/nonexistent/cmd 2>/dev/null; echo $?
: ${newvar:=fromcolon}; echo $newvar
eval "a=1; b=2"; echo $a$b
eval 'for i in 1 2; do echo e$i; done'
set -e; true; set +e; false; echo after-false
umask 027; umask; umask 022
read a b c <<E
one two three four
E
echo "$c|$b|$a"
IFS=: read u p rest <<E
root:x:0:0:root
E
echo "$u $rest"
read -r raw <<'E'
back\slash
E
echo "$raw"
read cooked <<'E'
back\slash con\
tinued
E
echo "$cooked"
echo | read nothing; echo "[$nothing]" $?
read eof < /dev/null; echo $?
type cd | grep -c .
command -v echo
command echo via-command
test; echo $?; test ""; echo $?; test x; echo $?
[ 1 -eq 1 -a 2 -eq 2 ]; echo $?; [ 1 -eq 2 -o 2 -eq 2 ]; echo $?
[ ! -e /nonexistent ]; echo $?; [ "(" = "(" ]; echo $?; [ -n = -n ]; echo $?
[ a \< b ]; echo $?; [ -z "" ]; echo $?; [ x != y ]; echo $?
ret() { return 5; echo not-reached; }; ret; echo $?
loop() { while true; do return 2; done; }; loop; echo $?
brk() { for i in 1 2 3; do [ $i = 2 ] && break; done; echo $i; }; brk
cnt() { for i in 1 2 3; do [ $i = 2 ] && continue; echo $i; done; }; cnt
wait; echo $?
true; echo $? $$ | wc -w | tr -d ' '
set -u; echo ${undefined-ok}; set +u
set -f; echo *; set +f
{ set -x; echo traced; set +x; } 2>/dev/null
exit 42
