# Redirections and here-documents.
d=${TMPDIR:-/tmp}/shtest.$$; mkdir $d && cd $d || exit 1
echo first > f; echo second >> f; cat f
cat < f | wc -l | tr -d ' '
echo err 2> e >&2; cat e
{ echo out; echo err >&2; } > o 2>&1; cat o
exec 3> three; echo to3 >&3; exec 3>&-; cat three
exec 4< f; read line <&4; read line2 <&4; exec 4<&-; echo "$line $line2"
while read l; do echo "got $l"; done < f
for i in 1 2; do echo $i; done > loop; cat loop
if true; then echo in-if; fi > cond; cat cond
f() { echo in-func; } > func; f; cat func
echo x > "name with space"; cat name*space
: > empty; [ -s empty ] || echo empty
echo a > f1 > f2; [ -s f1 ] || echo f1-empty; cat f2
cat <<A; cat <<B
first doc
A
second doc
B
cat <<EOF1 | tr a-z A-Z
piped doc $((2*21))
EOF1
x=var; cat <<E
"quotes" 'single' $x ${x}s `echo bt` \$x \\ \q
E
n=0; while read a; do n=$((n+1)); done <<E
1
2
3
E
echo $n
echo nope 2>/dev/null >/nonexistent/dir/file || echo failed
{ cat < /nonexistent; } 2>/dev/null || echo failed
echo keep; echo x 2>/dev/null >&7 || echo failed
( echo sub > subfile ); cat subfile
ls | sort | tr '\n' ' '; echo
echo hi 1>&2 2>/dev/null
echo ok >/dev/null
rdwr() { echo data 1<>rw; cat rw; }; rdwr
cd /; rm -r $d; echo cleaned
