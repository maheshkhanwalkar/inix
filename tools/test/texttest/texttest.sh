#!/bin/sh
# The text tools: each checked against what it should print.
# Prints "texttest: N failed" at the end; make test wants 0.

failed=0
check() {
	if [ "$2" != "$3" ]; then
		printf 'FAIL %s: expected [%s], got [%s]\n' "$1" "$2" "$3"
		failed=$((failed + 1))
	fi
}
# A command's output with its newlines as |.
flat() {
	"$@" | tr '\n' '|'
}

dir=$(mktemp -d) || exit 1
cd "$dir" || exit 1
printf 'one\ntwo\nthree\nfour\nfive\n' > lines
printf 'b 2\na 10\nc 1\na 10\nB 3\n' > keys

# basename, dirname, realpath, readlink
check basename sh "$(basename /src/sh.c .c)"
check 'basename /' / "$(basename /)"
check dirname /a/b "$(dirname /a/b//c/)"
check 'dirname name' . "$(dirname name)"
ln -s lines link
check readlink lines "$(readlink link)"
check 'readlink -f' "$(pwd)/lines" "$(readlink -f link)"
check realpath "$(pwd)/lines" "$(realpath ./link)"

# seq, yes
check seq '1|2|3|' "$(flat seq 3)"
check 'seq step' '10|7|4|1|' "$(flat seq 10 -3 1)"
check 'seq -w -s' '08,09,10' "$(seq -w -s, 8 10)"
check 'seq fraction' '0.5|1.0|1.5|' "$(flat seq 0.5 0.5 1.5)"
check yes 'y|y|' "$(yes | head -n 2 | tr '\n' '|')"

# head, tail
check tail 'four|five|' "$(flat tail -n 2 lines)"
check 'tail +' 'four|five|' "$(flat tail -n +4 lines)"
check 'tail pipe' 'five|' "$(cat lines | tail -n 1 | tr '\n' '|')"
check 'tail -c' 've|' "$(flat tail -c 3 lines)"

# sort, uniq
check sort 'B 3|a 10|a 10|b 2|c 1|' "$(flat sort keys)"
check 'sort -k2n' 'c 1|b 2|B 3|a 10|a 10|' "$(flat sort -k2n keys)"
check 'sort -rf' 'c 1|B 3|b 2|a 10|a 10|' "$(flat sort -rf keys)"
check 'sort -u' 'B 3|a 10|b 2|c 1|' "$(flat sort -u keys)"
check 'sort -t -k' 'c 1|a 10|b 2|B 3|' "$(sort -u keys | sort -t' ' -k2,2 | tr '\n' '|')"
check 'sort -c' 1 "$(sort -c keys 2>/dev/null; echo $?)"
check uniq 'a|b|a|' "$(printf 'a\na\nb\na\n' | uniq | tr '\n' '|')"
check 'uniq -c' '      2 a|      1 b|' "$(printf 'a\na\nb\n' | uniq -c | tr '\n' '|')"
check 'uniq -d' 'a|' "$(printf 'a\na\nb\n' | uniq -d | tr '\n' '|')"

# cut, tr
check 'cut -f' 'root:0|' "$(head -n 1 /etc/passwd | cut -d: -f1,3 | tr '\n' '|')"
check 'cut -c' 'ne|wo|' "$(head -n 2 lines | cut -c2-3 | tr '\n' '|')"
check 'cut -s' 'b|' "$(printf 'a\tb\nnone\n' | cut -f2 -s | tr '\n' '|')"
check tr HELLO "$(echo hello | tr a-z A-Z)"
check 'tr class' HELLO "$(echo hello | tr '[:lower:]' '[:upper:]')"
check 'tr -d' hll "$(echo hello | tr -d eo)"
check 'tr -s' 'a b' "$(echo 'a    b' | tr -s ' ')"
check 'tr -c' 'a_b_' "$(echo 'a.b' | tr -c 'a-z' _)"

# grep
check 'grep' 'two|three|' "$(flat grep '^t' lines)"
check 'grep -E' 'one|two|' "$(flat grep -E 'ne|wo' lines)"
check 'grep -c -v' 2 "$(grep -cv e lines)"
check 'grep -o' 'o|o|o|' "$(flat grep -o o lines)"
check 'grep -w' 'a b|' "$(printf 'ab\na b\n' | grep -w a | tr '\n' '|')"
check 'grep -x' 'two|' "$(flat grep -x 'tw.' lines)"
check 'grep -q' 0 "$(grep -q five lines; echo $?)"
check 'grep none' 1 "$(grep -q six lines; echo $?)"
check 'grep -l' 'lines|' "$(flat grep -l five lines keys)"
check 'grep -F' 'a.b|' "$(printf 'a.b\naxb\n' | grep -F a.b | tr '\n' '|')"
check 'grep -e -e' 'one|five|' "$(flat grep -e one -e five lines)"
check 'grep -n' '3:three|' "$(flat grep -n three lines)"
check 'grep \{\}' 'three|' "$(flat grep 'e\{2\}' lines)"

# ls
check 'ls -d' 'lines' "$(ls -d lines)"
check 'ls -F' 'lines|link@|' "$(ls -F | grep -e '^lines' -e '^link' | tr '\n' '|')"

# tee
check tee 'x|x|' "$(echo x | tee copy | tr '\n' '|'; cat copy | tr '\n' '|')"
echo y | tee -a copy > /dev/null
check 'tee -a' 'x|y|' "$(flat cat copy)"

# cksum -a sha256 (FIPS 180-2's example)
printf abc > abc
check 'cksum -a sha256' 'SHA256 (abc) = ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad' \
	"$(cksum -a sha256 abc)"
check 'cksum -qa sha256' 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad' \
	"$(cksum -q -a sha256 < abc)"
check 'cksum' '1219131554 3 abc' "$(cksum abc)"

# cmp, diff
cp lines same
check 'cmp same' 0 "$(cmp lines same; echo $?)"
sed 's/three/3/' lines > other
check cmp 'lines other differ: char 9, line 3' "$(cmp lines other)"
check 'cmp -s' 1 "$(cmp -s lines other; echo $?)"
check diff '3c3|< three|---|> 3|' "$(flat diff lines other)"
check 'diff -U1' '@@ -2,3 +2,3 @@| two|-three|+3| four|' \
	"$(diff -U1 lines other | tail -n +3 | tr '\n' '|')"
check 'diff same' 0 "$(diff lines same; echo $?)"
printf 'one\nfive\nsix\n' > fewer
check 'diff a d' '2,4d1|< two|< three|< four|5a3|> six|' "$(flat diff lines fewer)"

# patch (a unified diff: offsets, -R, -N, a new file, a reject), install
printf -- '--- work\n+++ work\n@@ -2,3 +2,3 @@\n two\n-three\n+3\n four\n' > d.diff
cp lines work
check patch 0 "$(patch -s < d.diff; echo $?)"
check 'patch result' "$(flat cat other)" "$(flat cat work)"
check 'patch -R' 0 "$(patch -s -R -i d.diff; echo $?)"
check 'patch -R result' "$(flat cat lines)" "$(flat cat work)"
(echo zero; echo again; cat lines) > work
check 'patch offset' 'patching file work|hunk 1 applied at line 4 (offset 2)|' "$(flat patch -i d.diff)"
check 'patch -N' 0 "$(patch -s -N -i d.diff; echo $?)"
check 'patch reject' 1 "$(patch -s -i d.diff 2> /dev/null; echo $?)"
check 'patch .rej' 1 "$(grep -c '^-three' work.rej)"
printf -- '--- /dev/null\n+++ b/made/in/dir\n@@ -0,0 +1 @@\n+made\n' > new.diff
check 'patch -p1 new file' made "$(patch -s -p1 < new.diff; cat made/in/dir)"
install -d -m 700 inst/a/b
install -m 600 lines other inst/a/b
install lines inst/prog
check 'install -d' 'drwx------' "$(ls -ld inst/a/b | cut -c1-10)"
# (Its parents from /: /tmp, a mount point, says EBUSY to mkdir.)
check 'install -d /' 0 "$(install -d "$dir/inst/abs"; echo $?)"
check 'install -m' '-rw-------|-rw-------|' "$(ls -l inst/a/b | grep -v '^total' | cut -c1-10 | tr '\n' '|')"
check install '-rwxr-xr-x' "$(ls -l inst/prog | cut -c1-10)"
check 'install copy' "$(flat cat lines)" "$(flat cat inst/a/b/lines)"

# mv's -f (automake's and libtool's) and -n
echo a > mv1; echo b > mv2
check 'mv -f' b "$(mv -f mv2 mv1 && cat mv1)"
echo c > mv2
check 'mv -n' 'b c' "$(mv -n mv2 mv1; echo $(cat mv1 mv2))"
check 'mv -- -x' x "$(echo x > ./-x; mv -- -x mv3 && cat mv3)"

# sed
check 'sed s' 'One|foO|' "$(printf 'one\nfoo\n' | sed 's/o/O/2;s/^o/O/' | tr '\n' '|')"
check 'sed g' 'f00|' "$(echo foo | sed 's/o/0/g')|"
check 'sed -n p' 'two|three|' "$(sed -n '/^t/p' lines | tr '\n' '|')"
check 'sed range d' 'one|five|' "$(sed '2,/four/d' lines | tr '\n' '|')"
check 'sed $' 'five|' "$(sed -n '$p' lines)|"
check 'sed groups' 'b-a|' "$(echo a-b | sed 's/\(.\)-\(.\)/\2-\1/')|"
check 'sed -E' '[oo]|' "$(echo oo | sed -E 's/(o+)/[\1]/')|"
check 'sed a i' '<|one|>|' "$(echo one | sed -e 'i <' -e 'a >' | tr '\n' '|')"
check 'sed join' 'one,two,three,four,five' "$(sed ':a;N;$!ba;s/\n/,/g' lines)"
check 'sed y' 'ONE' "$(echo one | sed 'y/eno/ENO/')"
check 'sed q' 'one|two|' "$(sed 2q lines | tr '\n' '|')"
check 'sed hold' 'two|one|' "$(head -n 2 lines | sed -n '1h;2{G;p}' | tr '\n' '|')"
# A long line cut in pieces with an empty replacement, as autoconf's
# config.status is written (s//'s replacement was read past its end).
long=$(seq 1000 1100 | tr '\n' ' ')
check 'sed s/re//, a long line in pieces' "$long" "$(echo "$long" | sed -n ':a
h
s/\(.\{148\}\)..*/\1/
p
g
s/.\{148\}//
t a' | tr -d '\n')"
cp lines edit
sed -i.bak 's/one/ONE/' edit
check 'sed -i' 'ONE|one|' "$(head -n 1 edit | tr '\n' '|')$(head -n 1 edit.bak | tr '\n' '|')"

# xargs
check xargs 'a b c' "$(printf 'a\nb c\n' | xargs)"
check 'xargs -n' 'a b|c|' "$(printf 'a b c\n' | xargs -n 2 | tr '\n' '|')"
check 'xargs -I' '[a]|[b]|' "$(printf 'a\nb\n' | xargs -I @ echo [@] | tr '\n' '|')"
check 'xargs quotes' 'x y|' "$(echo '"x y"' | xargs -n 1 | tr '\n' '|')"
check 'xargs status' 123 "$(echo x | xargs false; echo $?)"

# expr
check expr 7 "$(expr 1 + 2 '*' 3)"
check 'expr :' 3 "$(expr abc : '.*')"
check 'expr \(\)' b "$(expr abc : 'a\(.\)')"
check 'expr status' 1 "$(expr 0 >/dev/null; echo $?)"
check 'expr compare' 1 "$(expr b '>' a)"

# mktemp
t=$(mktemp)
check 'mktemp' 'yes' "$([ -f "$t" ] && echo yes)"
t2=$(mktemp -d -t xx.XXXX)
check 'mktemp -d' 'yes' "$([ -d "$t2" ] && echo yes)"
rm -r "$t" "$t2"

# mkdir -p, cp -r, rm -r
mkdir -p tree/a/b
check 'mkdir -p again' 0 "$(mkdir -p tree/a; echo $?)"
mkdir -m 700 private
check 'mkdir -m' 'drwx------' "$(ls -ld private | cut -c1-10)"
rmdir private
echo x > tree/a/b/f
printf '#!/bin/sh\necho run\n' > tree/x
chmod 755 tree/x
ln -s /bin tree/link
cp -r tree tcopy
check 'cp -r' 'x|/bin|run|' "$( (cat tcopy/a/b/f; readlink tcopy/link; tcopy/x) | tr '\n' '|')"
rm -r tcopy
check 'rm -r' 'gone' "$(rm -r tree && [ ! -e tree ] && [ -d /bin ] && echo gone)"
check 'rm -f' 0 "$(rm -f nonesuch; echo $?)"
check 'rm dir' 1 "$(mkdir d; rm d 2>/dev/null; echo $?)"
rmdir d

cd /
rm -r "$dir"
echo "texttest: $failed failed"
