#!/bin/sh
# Archives and administration: gzip, tar, accounts and groups, finding
# and signalling processes, nice, nohup, time, hostname and top.  Run as
# root; the accounts and the host name it makes are taken away again.
# Prints "admintest: N failed" at the end; make test wants 0.

failed=0
check() {
	if [ "$2" != "$3" ]; then
		printf 'FAIL %s: expected [%s], got [%s]\n' "$1" "$2" "$3"
		failed=$((failed + 1))
	fi
}
status() {
	"$@" > /dev/null 2>&1
	echo $?
}
# A field of a process's /proc/N/status.
proc_field() {
	grep "^$2 " /proc/$1/status | cut -d' ' -f2
}

dir=$(mktemp -d) || exit 1
cd "$dir" || exit 1

# gzip, gunzip, zcat
seq 1 20000 > seq
cp seq orig
sum=$(cksum < seq)
gzip seq
check 'gzip replaces' 'no yes' "$([ -e seq ] && echo yes || echo no) $([ -e seq.gz ] && echo yes || echo no)"
check 'gzip -t' 0 "$(status gzip -t seq.gz)"
check zcat "$sum" "$(zcat seq.gz | cksum)"
gunzip seq.gz
check gunzip "$sum" "$(cksum < seq)"
check 'gzip -9 -c | gzip -d' "$sum" "$(gzip -9 -c seq | gzip -d | cksum)"
check 'gzip -1 -k' "$sum" "$(gzip -1 -k seq && gunzip -c seq.gz | cksum)"
check 'gzip smaller' yes "$([ $(wc -c < seq.gz) -lt 40000 ] && echo yes || echo no)"
gzip -c orig > two.gz
printf 'abc\n' | gzip -c >> two.gz
check 'members' "$(cat orig; printf 'abc\n')" "$(zcat two.gz)"
echo plain > plain
check 'not gzip' 1 "$(status gzip -d -c plain)"
# 15 literals, then zeros matched 258 bytes at a time from offset 16: one
# match ends just as the 256 KiB read so far does, which once ended the
# stream there, the rest of the input unread.
{ printf 'ABCDEFGHIJKLMNO'; dd if=/dev/zero bs=1000 count=300 2>/dev/null; } > edge
check 'gzip: a match at the end of what was read' 300015 "$(gzip -c edge | gzip -dc | wc -c | tr -d ' ')"

# tar, plain and with gzip
mkdir -p src/a/b
echo one > src/a/one
echo deep > src/a/b/deep
ln -s one src/a/link
ln src/a/one src/hard
long=src/$(printf 'n%.0s' $(seq 1 60))/$(printf 'm%.0s' $(seq 1 60))
mkdir -p "$(dirname $long)" && echo long > "$long"
chmod 750 src/a
tar cf src.tar src
check 'tar t' 'src/|src/a/|src/a/b/|src/a/b/deep|' "$(tar tf src.tar | grep -e '^src/$' -e '^src/a/' | grep -v -e one -e link | sort | tr '\n' '|')"
mkdir out && tar xf src.tar -C out
check 'tar x' 'one|deep|long|' "$(cat out/src/a/one out/src/a/b/deep out/$long | tr '\n' '|')"
check 'tar link' one "$(readlink out/src/a/link)"
check 'tar hard link' 2 "$(ls -l out/src/hard | tr -s ' ' | cut -d' ' -f2)"
check 'tar mode' drwxr-x--- "$(ls -ld out/src/a | cut -c1-10)"
tar czf src.tgz src
check 'tar z noticed' "$(tar tf src.tar)" "$(tar tf src.tgz)"
mkdir out2 && tar xzf src.tgz -C out2 src/a/b
check 'tar x named' 'deep|no|' "$( { cat out2/src/a/b/deep; [ -e out2/src/a/one ] && echo yes || echo no; } | tr '\n' '|')"
check 'tar absolute refused' 0 "$(cd out2 && tar cf - $dir/plain 2>/dev/null | tar tf - | grep -c '^/')"
check 'gzip of tar' "$(tar tf src.tar)" "$(gzip -dc src.tgz | tar tf -)"
check 'tar --owner --group' 'user/wheel' "$(tar cf - --owner=user --group=wheel src/a/one | tar tvf - | tr -s ' ' | cut -d' ' -f2)"
check 'tar --numeric-owner' '1000/0' "$(tar cf - --owner=1000 --group=0 --numeric-owner src/a/one | tar tvf - | tr -s ' ' | cut -d' ' -f2)"
# A deep tree (as a port's work directory): 40 directories down.
deep=$(printf 'level/%.0s' $(seq 1 40))
mkdir -p "deeptree/$deep" && echo bottom > "deeptree/${deep}file"
check 'tar of a deep tree' '42|0' "$(tar cf - deeptree | tar tf - | wc -l | tr -d ' ')|$?"
mkdir out4 && tar cf - --owner=1000 --group=0 --numeric-owner src/a | tar xf - -C out4
check 'tar x: a directory, its owner' '1000 0' "$(stat out4/src/a | sed -n 's/.*Uid: \([0-9]*\).*Gid: \([0-9]*\).*/\1 \2/p')"
# A link before its target (as packages have unxz before xz): lchown and
# the times are of the link itself, which leads nowhere yet.
mkdir ahead && ln -s later ahead/first && echo later > ahead/later
tar cf ahead.tar -C ahead first later
mkdir out3 && check 'tar link before its target' 0 "$(cd out3 && tar xf ../ahead.tar 2>&1; echo $?)"
check 'that link' later "$(readlink out3/first)"
check 'lchown of a dangling link' 0 "$(ln -s nowhere dangling; chown -h 0:0 dangling; echo $?)"

# Groups and accounts: made by hand (adduser asks for a password).
echo 'tester:x:4242:' >> /etc/group
echo 'tester:x:4242:4242:Test User:/tmp/tester:/bin/sh' >> /etc/passwd
echo 'tester:*:::::::' >> /etc/shadow
check groupadd 0 "$(status groupadd -g 4300 testers)"
check 'groupadd again' 1 "$(status groupadd testers)"
check 'groupadd gid' 'testers:x:4300:' "$(grep '^testers:' /etc/group)"
usermod -aG testers,wheel tester
check 'usermod -aG' 'tester testers wheel' "$(groups tester | tr ' ' '\n' | sort | tr '\n' ' ' | sed 's/ $//')"
usermod -G testers tester
check 'usermod -G' 'tester testers' "$(groups tester)"
usermod -s /bin/false -c 'Renamed' tester
check 'usermod -s -c' 'Renamed:/tmp/tester:/bin/false' "$(grep '^tester:' /etc/passwd | cut -d: -f5-)"
usermod -L tester
check 'usermod -L' '!*' "$(grep '^tester:' /etc/shadow | cut -d: -f2)"
usermod -l tested tester
check 'usermod -l' 'tested|tested|testers:x:4300:tested' "$(cut -d: -f1 /etc/passwd | grep tested)|$(cut -d: -f1 /etc/shadow | grep tested)|$(grep '^testers:' /etc/group)"
check 'groupdel own group' 1 "$(status groupdel tester)"
echo hi > owned
chgrp testers owned
check chgrp testers "$(ls -l owned | tr -s ' ' | cut -d' ' -f4)"
chgrp -R 0 out
check 'chgrp -R' wheel "$(ls -l out/src/a/b | tr -s ' ' | cut -d' ' -f4)"
userdel tested
check userdel '0 0 0' "$(grep -c tested /etc/passwd) $(grep -c tested /etc/shadow) $(grep -c tested /etc/group)"
check 'userdel keeps a group of another name' 1 "$(grep -c '^tester:' /etc/group)"
groupdel tester
check groupdel 0 "$(status groupdel testers)"
check 'groupdel gone' 0 "$(grep -c '^testers:' /etc/group)"
check 'userdel root' 1 "$(status userdel root)"
check groups wheel "$(groups)"

# pgrep, pkill, nice, nohup, time
sleep 30 &
sleeper=$!
check pgrep "$sleeper" "$(pgrep -x sleep)"
check 'pgrep -l' "$sleeper sleep" "$(pgrep -l -P $$ '^sl')"
check 'pgrep none' 1 "$(status pgrep -x no-such-program)"
pkill -x sleep
wait $sleeper
check 'pkill' 143 $?
pkill -0 -x sleep
check 'pkill none' 1 $?
nice -n 19 sleep 5 &
nicer=$!
sleep 1
check 'nice priority' 30 "$(proc_field $(pgrep -P $nicer -x sleep) priority)"
check 'nice keeps it' 30 "$(nice -n 19 sh -c 'sleep 3 & sleep 1; grep "^priority " /proc/$!/status | cut -d" " -f2')"
pkill -x sleep
wait
check 'nice refuses' 125 "$(status nice -n -5 true)"
check 'usual priority' 16 "$(proc_field $$ priority)"
check nohup 'alive' "$(nohup sh -c 'kill -HUP $$; echo alive' 2>/dev/null)"
check "trap '' kept" 'alive' "$(sh -c "trap '' HUP; sh -c 'kill -HUP \$\$; echo alive'")"
check 'trap default' 129 "$(sh -c 'kill -HUP $$; echo alive' > /dev/null 2>&1; echo $?)"
check 'time -p' 'real|user|sys|' "$(time -p sleep 1 2>&1 >/dev/null | cut -d' ' -f1 | tr '\n' '|')"
check 'time status' 3 "$(status time sh -c 'exit 3')"

# hostname, top
check hostname inix "$(hostname)"
hostname box.example
check 'hostname set' 'box.example box box.example box.example' "$(hostname) $(hostname -s) $(uname -n) $(cat /etc/hostname)"
rm /etc/hostname
check 'hostname gone' inix "$(hostname)"
check 'top -b' yes "$(top -b -n 1 -d 0.2 | grep -q ' init$' && echo yes || echo no)"

cd / && rm -r "$dir"
echo "admintest: $failed failed"
