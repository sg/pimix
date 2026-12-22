# Aliases: what they stand for is put in place as each command is read.
alias say='echo said'
say hello
alias greet='say hi;' two='echo one; echo two'
greet there
two
alias
alias say two nosuch; echo status $?
alias 'bad name=x'; echo status $?

# the alias's own text does not use it again, and another alias in it is used
alias echo='echo [e]'
echo plain
alias ls2='echo listing' l=ls2
l more
unalias echo

# a word other than the first is used only after an alias that ends with a blank
alias run='env ' x='echo from-x'
run x arg
alias quiet='env'
quiet x 2>/dev/null; echo status $?

# quoting the word, or making it part of something else, keeps it from being used
\say quoted 2>/dev/null; echo status $?
'say' quoted 2>/dev/null; echo status $?
say=1; echo $say

# after assignments and redirections, and where a command begins after ; | && and (
v=1 say a; say b | cat; true && say c; (say d); { say e; }
echo $(say f) "$(say g)" `say h`

# an alias defined on a line is used from the next line on
alias late='echo late'; late 2>/dev/null; echo status $?
late

# a compound command in an alias, and the reserved words that cannot be one
alias loop='for i in 1 2; do echo i$i; done'
loop
alias if='echo no'
if true; then echo reserved; fi

# subshells, pipelines and eval know the aliases
(eval say in-subshell)
eval say in-eval | cat
f() { say in-function; }
alias say='echo changed'
f

# type and command -v
type say
command -v say

# unalias
unalias say nosuch; echo status $?
say gone 2>/dev/null; echo status $?
unalias -a
alias
unalias; echo status $?
