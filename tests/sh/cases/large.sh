# more than there is room for on a board without PSRAM
sh -c 'i=0; f() { i=$((i+1)); [ $i -lt 90 ] && f; }; f; echo $i'
x=$(seq 1 3000); echo ${#x}
long=$(seq 1 500 | tr '\n' ' '); cat <<E | wc -c | tr -d ' '
$long
$long
E
echo x | cat | cat | cat | cat | cat | cat | cat | cat | cat | cat
echo "$(echo "$(echo "$(echo "$(echo "$(echo five)")")")")"
for i in 1 2 3 4 5; do (exit $i) & eval "p$i=$!"; done
wait $p3; echo $?; wait $p5; echo $?; wait $p1; echo $?; wait; echo $?
