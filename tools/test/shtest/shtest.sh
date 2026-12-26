#!/bin/sh
# shtest: the shell's language, checked in the shell.
# Prints a line for each check that fails, then "shtest: N failed".

failed=0
t=/tmp/shtest.$$

check() {       # what expected actual
	if [ "$2" != "$3" ]; then
		echo "FAIL $1: expected [$2], got [$3]"
		failed=$((failed + 1))
	fi
}

# ------------------------------------------------- quoting and parameters
x='a b'
check 'double quotes' 'a b' "$x"
check 'single quotes' '$x' '$x'
check 'backslash' 'a$b' "a\$b"
check 'adjacent' 'a bc' "$x"c
set -- one "two three" four
check '$#' 3 $#
n=0; for a in "$@"; do n=$((n + 1)); done
check '"$@"' 3 $n
n=0; for a in $@; do n=$((n + 1)); done
check '$@ split' 4 $n
n=0; for a in "$@x"; do n=$((n + 1)); done
check '"$@x"' 3 $n
check '"$*"' 'one two three four' "$*"
check '${#x}' 3 ${#x}
unset u
check '${u:-d}' d "${u:-d}"
check '${u-d}, set and empty' '' "$(e=; echo "${e-d}")"
check '${u:=v}' v "${u:=v}"
check 'assigned' v "$u"
check '${x:+y}' y "${x:+y}"
check '${u:?}' 1 "$(sh -c 'echo ${nonesuch:?gone}' 2>/dev/null; echo $?)"
f=path/to/file.tar.gz
check '${f##*/}' file.tar.gz "${f##*/}"
check '${f#*/}' to/file.tar.gz "${f#*/}"
check '${f%.*}' path/to/file.tar "${f%.*}"
check '${f%%.*}' path/to/file "${f%%.*}"
check 'tilde' "$HOME" ~
check '$$ in a subshell' $$ "$(echo $$)"

# ------------------------------------------------------------- arithmetic
check 'precedence' 7 $((1 + 2 * 3))
check 'variables' 12 "$(a=5; echo $((a * 2 + 2)))"
i=0; : $((i += 4))
check 'assignment' 4 $i
check 'ternary' 1 $((3 > 2 ? 1 : 0))
check 'hex and shifts' 32 $((0x2 << 4))
check 'division by zero' 1 "$(sh -c 'echo $((1 / 0))' 2>/dev/null; echo $?)"

# ------------------------------------------------- command substitution
check '$()' hello "$(echo hello)"
check 'backquotes' hello "`echo hello`"
check 'nested' 'a b' "$(echo "$(echo a) b")"
check 'sees variables' 'a b' "$(echo "$x")"
check 'trailing newlines' 'a' "$(printf 'a\n\n\n')"
check 'IFS' 3 "$(IFS=:; set -- $(echo a:b:c); echo $#)"

# ------------------------------------------------------------ control
if true; then r=yes; else r=no; fi
check 'if' yes $r
if false; then r=1; elif true; then r=2; else r=3; fi
check 'elif' 2 $r
n=0; while [ $n -lt 5 ]; do n=$((n + 1)); done
check 'while' 5 $n
n=0; until [ $n -ge 3 ]; do n=$((n + 1)); done
check 'until' 3 $n
s=; for w in a b c; do s=$s$w; done
check 'for' abc $s
s=; for w in 1 2 3 4 5; do [ $w = 2 ] && continue; [ $w = 4 ] && break; s=$s$w; done
check 'break and continue' 13 $s
s=; for a in 1 2; do for b in x y; do [ $b = y ] && continue 2; s=$s$a$b; done; done
check 'continue 2' 1x2x $s
case hello.c in *.h) r=h ;; *.c|*.cc) r=c ;; *) r=other ;; esac
check 'case' c $r
case "$x" in 'a b') r=quoted ;; *) r=no ;; esac
check 'case, quoted' quoted $r
r=$(if true
then
	echo lines
fi)
check 'over lines' lines "$r"

# ------------------------------------------------------------ functions
add() { echo $(($1 + $2)); }
check 'function' 5 "$(add 2 3)"
fact() {
	if [ $1 -le 1 ]; then echo 1; else echo $(($1 * $(fact $(($1 - 1))))); fi
}
check 'recursion' 120 "$(fact 5)"
ret() { return 3; }
ret
check 'return' 3 $?
g=global
scope() { local g=local; echo $g; }
check 'local' local "$(scope)"
scope > /dev/null
check 'local put back' global $g
nargs() { echo $#:$1; }
check 'arguments' '2:a' "$(nargs a b)"
check 'ours put back' 3 $#
counter=0
bump() { counter=$((counter + 1)); }
bump; bump
check 'changes the shell' 2 $counter

# ---------------------------------------- pipelines and redirections
check 'pipeline' b "$(printf 'a\nb\n' | grep b)"
echo one > $t
echo two >> $t
check '> and >>' 'one,two,' "$(while read l; do printf '%s,' "$l"; done < $t)"
read first < $t
check 'read <' one "$first"
echo a b c | read p q
check '| read' 'a|b c' "$p|$q"
n=0; printf '1\n2\n3\n' | while read l; do n=$((n + l)); done
check '| while' 6 $n
{ echo x; echo y; } > $t
check 'a group, redirected' 'x y' "$(echo $(cat $t))"
cat > $t <<EOF
line $x
EOF
check 'here-document' 'line a b' "$(cat $t)"
r=$(cat <<'EOF'
line $x
EOF
)
check 'quoted here-document' 'line $x' "$r"
r=$(cat <<-EOF
	tabbed
	EOF
)
check '<<-' tabbed "$r"
check '2>&1' err "$(sh -c 'echo err >&2' 2>&1)"
check '>&2' '' "$(echo hidden 2>/dev/null >&2)"
exec 3> $t
echo three >&3
exec 3>&-
check 'exec 3>' three "$(cat $t)"
rm $t

# ------------------------------------------- status, subshells, jobs
v=outer; (v=inner)
check 'subshell' outer $v
# A subshell is given all our state, as configure scripts' grows: here
# some 170 KB (more than the 64 KiB a process was given at most).
big=$(seq 1 30000 | tr '\n' ' ')
check 'a big state, $(...)' ${#big} "$(echo ${#big})"
check 'a big state, ( )' 30000 "$( (set -- $big; echo $#) )"
check 'a big state, a pipeline' 1 "$(echo "$big" | wc -l | tr -d ' ')"
unset big
(exit 3)
check 'its status' 3 $?
false || r=or
check '||' or $r
true && r=and
check '&&' and $r
! false
check '!' 0 $?
check 'a pipeline' 0 "$(false | true; echo $?)"
sh -c 'exit 7'
check 'sh -c' 7 $?
check 'set -e' before "$(sh -c 'set -e; echo before; false; echo after')"
check 'set -e, if' ok "$(sh -c 'set -e; if false; then :; fi; false || true; echo ok')"
check 'set -u' 1 "$(sh -c 'set -u; echo $nonesuch' 2>/dev/null; echo $?)"
check 'eval' 'a b' "$(eval 'echo "$x"')"
check 'trap EXIT' bye "$(sh -c 'trap "echo bye" EXIT; true')"
check "trap ''" alive "$(sh -c "trap '' TERM; kill \$\$; echo alive")"
check "trap '' to commands" alive "$(sh -c "trap '' TERM; sh -c 'kill \$\$; echo alive'")"
check '& and wait' done "$( (sleep 0; echo done) & wait)"
sleep 5 &
kill $!
wait $!
check 'kill $!' 143 $?

# ------------------------------------------------------------ builtins
check 'test' yes "$(if [ -d / -a ! -f / ]; then echo yes; fi)"
check 'test, numbers' 0 "$(test 10 -gt 9; echo $?)"
check 'test, strings' 1 "$(test abc = abd; echo $?)"
check 'printf' '  42|x  |ff' "$(printf '%4d|%-3s|%x' 42 x 255)"
check 'printf again' 'a-b-' "$(printf '%s-' a b)"
check 'echo -e' "$(printf 'a\tb')" "$(echo -e 'a\tb')"
check 'echo -n' 'ab' "$(echo -n a; echo b)"
r=$(set -- -a -b v rest
	while getopts ab: o; do printf '%s%s,' "$o" "${OPTARG:+=$OPTARG}"; done
	shift $((OPTIND - 1)); printf '%s' "$1")
check 'getopts' 'a,b=v,rest' "$r"
check 'type' 'cd is a shell builtin' "$(type cd)"
check 'command -v' /bin/ls "$(command -v ls)"
check 'shift' four "$(shift 2; echo $1)"
check 'read -r' 'a\b' "$(echo 'a\b' | (read -r l; echo "$l"))"
check 'export' val "$(export EV=val; sh -c 'echo $EV')"
check 'just for one command' tmp "$(TV=tmp sh -c 'echo $TV')"
check 'and gone' '' "${TV-}"
check 'unset -f' 127 "$(add() { :; }; unset -f add; add 2>/dev/null; echo $?)"

# ------------------------------------------------------- wildcards
check 'wildcard' /bin/sh "$(echo /bin/s[h])"
check 'no match' '/nonesuch/*' "$(echo /nonesuch/*)"
check 'quoted' '/bin/s[h]' "$(echo '/bin/s[h]')"
check 'set -f' '/bin/s[h]' "$(set -f; echo /bin/s[h])"

# ------------------------------------------------------------ scripts
echo 'echo $1' > $t
check 'sh file' arg "$(sh $t arg)"
printf '#!/bin/sh\necho hi $1\n' > $t
chmod +x $t
check '#!' 'hi there' "$($t there)"
echo 'echo plain' > $t
check 'no #!' plain "$($t)"
echo 'sourced=yes' > $t
. $t
check '.' yes "$sourced"
# (A script is parsed as its lines come: a \ at a line's end goes on.)
printf 'echo one \\\n\ttwo\necho thr\\\nee\n' > $t
check 'continued lines' 'one two|three' "$(sh $t | tr '\n' '|' | sed 's/|$//')"

# (Commands given one open file share its offset, as POSIX has them.)
{ seq 1 3; seq 4 5; } > $t
check 'a group to one file' '1,2,3,4,5,' "$(tr '\n' , < $t)"
for i in 1 2 3; do echo $i | cat; done > $t
check 'a loop to one file' '1,2,3,' "$(tr '\n' , < $t)"
check 'reading after a command' '2 13' "$({ read a; sh -c 'read b; echo $b'; read c; echo $a$c; } < $t | tr '\n' ' ' | sed 's/ $//')"
rm $t

echo "shtest: $failed failed"
