# Word expansion: file name patterns, field splitting, parameters and arithmetic.
d=${TMPDIR:-/tmp}/shglob.$$; mkdir $d && cd $d || exit 1
touch a.c b.c c.h .hidden "sp ace"; mkdir sub; touch sub/x.c sub/y.c
echo *.c; echo *.z; echo "*.c" '*.c' \*.c; echo ?.h; echo [ab].c; echo [!a].c
echo */*.c; echo sub/*; echo .h*; echo *; echo s*/
v='*.c'; echo $v; echo "$v"
for f in *.c; do echo "f=$f"; done
p="sp ace"; ls "$p"; ls sp*
x='a b  c'; set -- $x; echo $#; set -- "$x"; echo $#
x=' lead trail '; set -- $x; echo "$#:$1:$2"
IFS=,; x='a,b,,c,'; set -- $x; echo "$#:$1:$2:$3:$4"; unset IFS
IFS=' ,'; x='a , b,c'; set -- $x; echo "$#:$1:$2:$3"; unset IFS
IFS=; x='a b'; set -- $x; echo "$#:$1"; unset IFS
e=; set -- a $e b; echo $#; set -- a "$e" b; echo $#; set -- a ''$e b; echo $#
set -- "a b" c; x="$@"; echo "$x"; x=$*; echo "$x"
set --; for i in "$@"; do echo never; done; for i in "x$@y"; do echo "[$i]"; done
set -- 1 2; for i in "a$@b"; do echo "[$i]"; done
path=/usr/local/lib/libfoo.so.1
echo ${path##*/} ${path%/*} ${path#*/} ${path%%.*} ${path%.*}
echo "${path##*/}" "${#path}"
f=file.tar.gz; echo ${f%.*} ${f%%.*} ${f#*.} ${f##*.}
u=; echo "[${u:-d}]" "[${u-d}]" "[${u:+s}]" "[${u+s}]"
echo "${u:-"quoted default"}" ${u:-two words} "${u:-$f}"
n=5; echo $((n)) $((n+1)) $(($n*2)) $((-n)) $((!n)) $((~n)) $((n>3?1:0)) $((n==5)) $((n!=5))
echo $((0x10)) $((010)) $((1+2)) $(( 7 / 2 )) $((7%2)) $((2*(3+4)))
i=1; echo $((i+=4)) $i $((i=i+1)) $i
echo ~ | grep -c /; h=~; [ "$h" = "$HOME" ] && echo tilde-assign
echo "~" '~' a~
echo ~root ~root/bin ~no-such-user ~"root" ~ro\ot
echo ${1+"$@"} end
echo "$(echo 'single in dq')" "$(echo "dq in dq")" '$(not run)'
echo "a\"b" "a\$b" "a\\b"
echo a"b"c'd'e\f
echo "${f}" "$f" ${f} "${f}suffix" "$f.suffix"
echo $f$f ${f}${f} "$f$f"
echo "$((1+1))" '$((1+1))' $((1+1))$((2+2))
echo ${#} ${#f} $# "$#"
long=$(seq 1 300 | tr '\n' ' '); set -- $long; echo $# ${#long}
cd /; rm -r $d
