# trap, kill, wait and jobs, in a shell that is running a script

# the commands of a trap run once the command the signal arrived in is over
trap 'echo "got usr1, status $?"' USR1
false
kill -USR1 $$
echo "after, status $?"
trap 'echo got term' 15
trap
kill -s TERM $$
kill -TERM $$
kill -15 $$
trap - USR1 TERM
trap
echo "reset $?"

# one that is ignored stays ignored in what the shell starts; a trap does not carry over
trap '' USR2
kill -USR2 $$
sh -c 'kill -USR2 $$; echo "ignored by a child too"'
trap 'echo not this' INT
sh -c 'kill -INT $$; echo not reached'
echo "child ended by the signal: $?"
trap - USR2 INT

# when the shell ends
sh -c 'trap "echo bye" EXIT; echo working'
sh -c 'trap "echo bye" EXIT; exit 3'
echo "status $?"
sh -c 'trap "echo bye; exit 4" EXIT; exit 3'
echo "status $?"
sh -c 'trap "echo bye" 0; trap; trap - EXIT; echo no more'
(trap 'echo out of the parentheses' EXIT; echo in the parentheses)
sh -c 'trap "echo not on exec" EXIT; exec true'

# what cannot be done
trap 'echo no' KILL
echo "kill $?"
trap 'echo no' NOSUCH
echo "nosuch $?"
kill -NOSUCH $$
echo "kill nosuch $?"
kill
echo "kill nothing $?"
kill -l 143
kill -l 9
kill -l 2

# waiting for what was started in the background
true &
wait $!
echo "true $?"
false &
wait $!
echo "false $?"
(exit 7) &
wait $!
echo "seven $?"
sh -c 'exit 9' &
first=$!
sh -c 'exit 8' &
wait $first
echo "nine $?"
wait $!
echo "eight $?"
wait 99999
echo "unknown $?"
wait
echo "all $?"

# ending it
sleep 100 &
kill $!
wait $!
echo "terminated $?"
sleep 100 &
kill -9 $!
wait $!
echo "killed $?"
sleep 100 &
sleep 100 &
jobs
jobs %2
jobs -p %1 > ${TMPDIR:-/tmp}/jobs.$$; grep -c . ${TMPDIR:-/tmp}/jobs.$$; rm ${TMPDIR:-/tmp}/jobs.$$
jobs %9; echo "jobs $?"
kill %1 %2
wait %1
echo "job one $?"
wait %2
echo "job two $?"
jobs
kill %7
echo "no such job $?"

# the interrupt key does not reach what a script starts in the background
sh -c 'kill -INT $$; echo "not interrupted"' &
wait $!
echo "background $?"

# a signal with a trap cuts a wait short
trap 'echo trapped' USR1
sleep 100 &
sleeper=$!
(sleep 1; kill -USR1 $$) &
wait $sleeper
[ $? -gt 128 ] && echo "the wait was cut short"
kill $sleeper
wait $sleeper
echo "then $?"
trap - USR1

# a pipeline's status, and a loop that reads from one, are as they were
echo one two | while read a b; do echo "$b $a"; done
true | false
echo "pipe $?"
