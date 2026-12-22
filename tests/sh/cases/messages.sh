# What the shell says when it cannot do what was asked.
sh -c 'echo ok; echo )'; echo $?
sh -c 'if true; then echo'; echo $?
sh -c 'echo "no end'; echo $?
sh -c 'case x in'; echo $?
sh -c 'echo $(echo'; echo $?
sh -c 'echo ${x'; echo $?
sh -c '| cat'; echo $?
sh -c 'a=1; unset a; set -u; echo $a; echo no'; echo $?
sh -c 'echo ${a?}; echo no'; echo $?
sh -c 'echo ${a:?not here}; echo no'; echo $?
sh -c 'echo ${a%'; echo $?
sh -c 'echo ${!}'; echo $?
sh -c 'echo $((1+))'; echo $?
sh -c 'echo $((1/0))'; echo $?
sh -c 'echo $((08))'; echo $?
sh -c 'readonly r=1; r=2; echo no'; echo $?
sh -c 'readonly r=1; unset r; echo "still $r"'; echo $?
sh -c 'no-such-command; echo $?'
sh -c 'f() { f; }; f; echo no'; echo $?
sh -c 'shift 3; echo $?' sh a
sh -c 'break 0; echo $?'
sh -c 'exit not-a-number'; echo $?
sh -c 'cd /no/such/directory; echo $?' 2>/dev/null
sh -c 'return; echo $?'
sh -c 'echo x >&9; echo $?'
sh -c '. ./no-such-file; echo no'; echo $?
sh -c 'set -o nosuch; echo $?'
sh -c; echo $?
sh -c '[ 1 -eq ]; echo $?; [ a -eq 1 ]; echo $?; [ 1 = 1; echo $?'
printf 'echo one\necho )\necho two\n' > ${TMPDIR:-/tmp}/shmsg.$$; sh ${TMPDIR:-/tmp}/shmsg.$$ 2>&1 | sed 's|.*shmsg[^:]*|FILE|'; rm ${TMPDIR:-/tmp}/shmsg.$$
