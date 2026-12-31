#!/bin/sh
# The disk tools: dd, truncate, du, gpt, mkfs and fsck, on files and on
# the test disk (disktest nvme0n1: its first partition is made over).
# Prints "disktest: N failed" at the end; make test wants 0.

failed=0
check() {
	if [ "$2" != "$3" ]; then
		printf 'FAIL %s: expected [%s], got [%s]\n' "$1" "$2" "$3"
		failed=$((failed + 1))
	fi
}
# A file's size.
size() {
	ls -l "$1" | tr -s ' ' | cut -d' ' -f5
}
# A command's exit status.
status() {
	"$@" > /dev/null 2>&1
	echo $?
}
# Its output's last line, and its exit status: "line|status".
last() {
	o=$("$@" 2>&1)
	s=$?
	printf '%s|%s' "$(printf '%s\n' "$o" | tail -n 1)" "$s"
}
# Stop the newest server named $1, as a crash would, and drop its mount.
crash() {
	kill -9 "$(pgrep -n "$1")"
	sleep 1
	umount /mnt 2> /dev/null
}

disk=${1:?usage: disktest disk}
part=/srv/blk/${disk}p1
dir=$(mktemp -d) || exit 1
cd "$dir" || exit 1

# truncate, dd, du
truncate -s 1M f
check 'truncate -s' 1048576 "$(size f)"
truncate -s -512K f
check 'truncate -s -' 524288 "$(size f)"
truncate -s +1K f
check 'truncate -s +' 525312 "$(size f)"
truncate -c -s 1K none
check 'truncate -c' no "$([ -e none ] && echo yes || echo no)"
seq 1 1000 > lines
dd if=lines of=copy bs=100 status=none
check dd "$(cksum < lines)" "$(cksum < copy)"
check 'dd skip count' 2 "$(dd if=lines bs=2 skip=1 count=1 status=none)"
printf 'X' | dd of=copy bs=1 seek=2 conv=notrunc status=none
check 'dd seek notrunc' '1|X|3|' "$(head -n 3 copy | tr '\n' '|')"
check 'dd counts' '2+1 records in' "$(dd if=lines of=/dev/null bs=1500 2>&1 | head -n 1)"
mkdir -p tree/a
dd if=/dev/zero of=tree/a/big bs=1K count=64 status=none
big=$(du -s tree | cut -f1)
check 'du -s' yes "$([ "$big" -ge 64 ] && echo yes || echo no)"
check 'du -a' 'tree/a/big|tree/a|tree|' "$(du -a tree | cut -f2 | tr '\n' '|')"
check 'du -d 0' 'tree|' "$(du -d 0 tree | cut -f2 | tr '\n' '|')"

# gpt, on an image
truncate -s 8M g.img
gpt create g.img
gpt add -t efi -s 2M -l boot g.img > /dev/null
gpt add -l data g.img > /dev/null
check 'gpt show' '1 2048 6143 efi boot|2 6144 16350 linux data|' \
	"$(gpt show g.img | tail -n +3 | tr -s ' ' | cut -d' ' -f2,3,4,6,7 | tr '\n' '|')"
gpt remove -i 1 g.img
check 'gpt remove' '2|' "$(gpt show g.img | tail -n +3 | tr -s ' ' | cut -d' ' -f2 | tr '\n' '|')"
check 'gpt create again' 1 "$(status gpt create g.img)"
check 'gpt create -f' 0 "$(status gpt create -f g.img)"
check 'gpt on the disk' 'efi ESP|' \
	"$(gpt show /srv/blk/$disk | tail -n +3 | tr -s ' ' | cut -d' ' -f6,7 | tr '\n' '|')"

# FAT: made on a file, then on the disk, mounted, written and checked
truncate -s 4M fat.img
check 'mkfs.fat' 'fat.img: FAT12, 2036 clusters of 2048 bytes' "$(mkfs.fat fat.img)"
check 'fsck.fat clean' 0 "$(status fsck.fat fat.img)"
check 'mkfs.fat refuses' 1 "$(status mkfs.fat fat.img)"
mkfs.fat -q -I -n scratch $part
mount -t msdosfs blk/${disk}p1 /mnt && {
	seq 1 20000 > /mnt/seq.txt
	mkdir /mnt/sub && echo deep > /mnt/sub/deep.txt
	umount /mnt
}
check 'fsck.fat after use' 0 "$(status fsck.fat $part)"
mount -t msdosfs blk/${disk}p1 /mnt && {
	check 'FAT kept it' "$(seq 1 20000 | cksum)" "$(cksum < /mnt/seq.txt)"
	umount /mnt
}
# Clusters in use in the first FAT (at sector 1), by no file, so the
# FATs differ: found (4), repaired (1), then clean.
printf 'abcd' | dd of=fat.img bs=1 seek=520 conv=notrunc status=none
check 'fsck.fat -n finds' 4 "$(status fsck.fat -n fat.img)"
check 'fsck.fat -y repairs' 1 "$(status fsck.fat -y fat.img)"
check 'fsck.fat then clean' 0 "$(status fsck.fat fat.img)"

# ext2 (and ext3): made on the disk, mounted, written and checked
mkfs.ext2 -q -F -j -L scratch $part
check 'fsck.ext2 new' 0 "$(status fsck.ext2 $part)"
mount -t ext2fs blk/${disk}p1 /mnt && {
	seq 1 50000 > /mnt/seq.txt
	mkdir -p /mnt/a/b && echo deep > /mnt/a/b/deep.txt
	ln /mnt/seq.txt /mnt/a/link
	ln -s ../seq.txt /mnt/a/sym
	rm /mnt/a/b/deep.txt
	umount /mnt
}
check 'fsck.ext2 after use' 0 "$(status fsck.ext2 $part)"
mount -t ext2fs blk/${disk}p1 /mnt && {
	check 'ext2 kept it' "$(seq 1 50000 | cksum)" "$(cksum < /mnt/a/link)"
	umount /mnt
}
# A wrong free count in the superblock (at 1024 + 12): found, repaired.
truncate -s 8M e.img
mkfs.ext2 -q e.img
dd if=/dev/zero of=e.img bs=1 seek=1036 count=4 conv=notrunc status=none
check 'fsck.ext2 -n finds' 4 "$(status fsck.ext2 -n e.img)"
check 'fsck.ext2 -y repairs' 1 "$(status fsck.ext2 -y e.img)"
check 'fsck.ext2 then clean' 0 "$(status fsck.ext2 e.img)"

# Checking at boot (-p): only what says it needs it.  Clean: not checked.
check 'fsck.ext2 -p clean' 'e.img: clean|0' "$(last fsck.ext2 -p e.img)"
check 'fsck.ext2 -p -f checks' 'e.img: 11/2048 files, 530/8192 blocks|0' \
	"$(last fsck.ext2 -p -f e.img)"
# Damage noted by ext2fs (the superblock's state, at 1024 + 58: valid,
# errors): checked, and clean once nothing is found.
printf '\003' | dd of=e.img bs=1 seek=1082 conv=notrunc status=none
check 'fsck.ext2 -p damage noted' 'e.img: 11/2048 files, 530/8192 blocks|0' \
	"$(last fsck.ext2 -p e.img)"
check 'fsck.ext2 -p then clean' 'e.img: clean|0' "$(last fsck.ext2 -p e.img)"
# A crash, without a journal: a file unlinked while open is an orphan
# (inode, blocks) to free; the file system is not clean.
mkfs.ext2 -q -F $part
mount -t ext2fs blk/${disk}p1 /mnt && {
	seq 1 50000 > /mnt/seq.txt
	sleep 60 < /mnt/seq.txt &
	holder=$!
	rm /mnt/seq.txt
	sync
	crash ext2fs
	kill $holder
}
check 'fsck.ext2 -p after a crash' 1 "$(status fsck.ext2 -p $part)"
check 'fsck.ext2 -p then clean' "$part: clean|0" "$(last fsck.ext2 -p $part)"
# With a journal to replay: ext2fs -R replays it, and it is clean.
gzip -dc /tests/journal.img.gz | dd of=$part bs=65536 status=none
check 'fsck.ext2 -p replays' "ext2fs: journal: replayed 1 transactions|$part: clean|0" \
	"$(fsck.ext2 -p $part > out 2>&1; s=$?; tr '\n' '|' < out; echo $s)"
mount -r -t ext2fs blk/${disk}p1 /mnt && {
	check 'the journal replayed' 'from the jou' "$(cat /mnt/f)"
	umount /mnt
}
# Damage it leaves (fsck -p, as at boot) stays noted on it, and it is
# mounted read-only, mount says, until a check leaves none.
gzip -dc /tests/damaged.img.gz | dd of=$part bs=65536 status=none
check 'fsck -p: errors left' 4 "$(status fsck -p blk/${disk}p1)"
check 'lsblk -f: errors noted' 1 "$(lsblk -f | grep -c "^${disk}p1 .*(errors noted)$")"
# (Its output to a file: the server it starts keeps a pipe open.)
mount blk/${disk}p1 /mnt > out 2>&1
check 'mount: errors noted' "mount: /mnt has errors noted on it: it is mounted read-only; to repair it, as root: fsck -y blk/${disk}p1" \
	"$(grep '^mount:' out)"
check 'mount: read-only' "ext2fs blk/${disk}p1 (read-only)" "$(mount | grep '^/mnt ' | tr -s ' ' | cut -d' ' -f2-)"
check 'mount: its files' 'file a' "$(cat /mnt/a)"
check 'mount -u refused' 1 "$(status mount -u /mnt)"
# (Read-only, it does not claim the disk: fsck -y may go over it, for a reboot after.)
check 'fsck.ext2 -y while read-only' 4 "$(status fsck.ext2 -y $part)"
umount /mnt
check 'fsck.ext2 -p still' 4 "$(status fsck.ext2 -p $part)"
mount -t ext2fs blk/${disk}p1 /mnt > /dev/null 2>&1
check 'mount -t: read-only too' 1 "$(status touch /mnt/x)"
umount /mnt

# FAT: FAT12 has no dirty flag, so is always checked; FAT16 and 32 have.
check 'fsck.fat -p FAT12' 'fat.img: FAT12, 0 files, 0 directories, 0/2036 clusters used|0' \
	"$(last fsck.fat -p fat.img)"
mkfs.fat -q -I $part
mount -t msdosfs blk/${disk}p1 /mnt && {
	echo kept > /mnt/f.txt
	umount /mnt
}
check 'fsck.fat -p clean' "$part: clean|0" "$(last fsck.fat -p $part)"
mount -t msdosfs blk/${disk}p1 /mnt && {
	seq 1 1000 > /mnt/seq.txt
	sync
	crash msdosfs
}
check 'fsck.fat -p after a crash' 'not unmounted cleanly' \
	"$(fsck.fat -p $part | head -n 1 | sed 's/^.*: //')"
check 'fsck.fat -p then clean' "$part: clean|0" "$(last fsck.fat -p $part)"
# Errors noted (FAT[1]'s "no errors" bit clear, as fsck.fat leaves it
# when it cannot repair them; FAT16's FAT[1] is at 514): mounted
# read-only until a check finds none.
mkfs.fat -q -I -F 16 $part
printf '\277' | dd of=$part bs=1 seek=515 conv=notrunc status=none
check 'FAT: errors noted' 1 "$(lsblk -f | grep -c "^${disk}p1 .*(errors noted)$")"
mount blk/${disk}p1 /mnt > /dev/null 2>&1
check 'FAT: read-only' "msdosfs blk/${disk}p1 (read-only)" \
	"$(mount | grep '^/mnt ' | tr -s ' ' | cut -d' ' -f2-)"
umount /mnt
check 'fsck.fat -p checks it' 'errors were noted on it' \
	"$(fsck.fat -p $part | head -n 1 | sed 's/^.*: //')"
mount blk/${disk}p1 /mnt > /dev/null 2>&1
check 'FAT: then writable' "msdosfs blk/${disk}p1" "$(mount | grep '^/mnt ' | tr -s ' ' | cut -d' ' -f2-)"
umount /mnt

# Remounting (mount -u): read-only, made writable in place, a file
# held open on it throughout.
mkfs.ext2 -q -F -j $part
mount -t ext2fs blk/${disk}p1 /mnt && {
	seq 1 1000 > /mnt/seq.txt
	umount /mnt
}
mount -r -t ext2fs blk/${disk}p1 /mnt && {
	exec 3< /mnt/seq.txt
	read first <&3
	check 'read-only refuses' 1 "$(status touch /mnt/new)"
	check 'mount -u' 0 "$(status mount -u /mnt)"
	check 'mount -u: writable' 'ext2fs blk/'${disk}'p1' \
		"$(mount | grep '^/mnt ' | tr -s ' ' | cut -d' ' -f2-)"
	check 'mount -u: writes' 0 "$(status touch /mnt/new)"
	read second <&3
	check 'mount -u: open files' '1 2' "$first $second"
	exec 3<&-
	check 'mount -u again' 0 "$(status mount -u /mnt)"
	umount /mnt
}
check 'mount -u: clean after' 0 "$(status fsck.ext2 $part)"
# A journal replayed in memory, read-only, goes onto the disk.
gzip -dc /tests/journal.img.gz | dd of=$part bs=65536 status=none
mount -r -t ext2fs blk/${disk}p1 /mnt 2> /dev/null && {
	mount -u /mnt 2> /dev/null
	check 'mount -u: the journal' 'from the jou' "$(cat /mnt/f)"
	umount /mnt
}
check 'mount -u: journal replayed' 0 "$(status fsck.ext2 $part)"
# FAT likewise; and only a file system mounted at the directory remounts.
mkfs.fat -q -I $part
mount -r -t msdosfs blk/${disk}p1 /mnt && {
	check 'FAT read-only refuses' 1 "$(status touch /mnt/new)"
	mount -u /mnt
	echo kept > /mnt/f.txt
	umount /mnt
}
check 'FAT mount -u: clean after' "$part: clean|0" "$(last fsck.fat -p $part)"
check 'mount -u: not a mount' 1 "$(status mount -u /mnt)"

# gpt on the disk itself: it reads its partitions again at once, new
# ones named, one gone failing (and left out by lsblk).
parts() {
	lsblk | grep "^${disk}p" | tr -s ' ' | cut -d' ' -f1,2 | tr '\n' '|'
}
gpt create -f /srv/blk/$disk
gpt add -t efi -s 8M /srv/blk/$disk > /dev/null
gpt add /srv/blk/$disk > /dev/null
check 'gpt: partitions read again' "${disk}p1 8|${disk}p2 1014|" "$(parts)"
check 'gpt: a new partition' 0 "$(status mkfs.ext2 -q -F /srv/blk/${disk}p2)"
gpt remove -i 2 /srv/blk/$disk
check 'gpt: a partition gone' "${disk}p1 8|" "$(parts)"
check 'gpt: its name fails' 1 "$(status dd if=/srv/blk/${disk}p2 of=/dev/null count=1)"
gpt create -f /srv/blk/$disk
gpt add /srv/blk/$disk > /dev/null
check 'gpt: one again' "${disk}p1 1022|" "$(parts)"

# ext4:
# made, used, and checked; files in extents; then a crash, after which
# what was synced is kept.
mkfs.ext2 -q -F -t ext4 $part
check 'ext4 new' 0 "$(status fsck.ext2 $part)"
mount -t ext2fs blk/${disk}p1 /mnt && {
	dd if=/dev/zero of=/mnt/big bs=64K count=256 status=none
	seq 1 50000 > /mnt/seq.txt
	mkdir /mnt/many
	i=0
	while [ $i -lt 300 ]; do
		echo $i > /mnt/many/f$i
		i=$((i + 1))
	done
	rm /mnt/many/f1*
	umount /mnt
}
check 'ext4 after use' 0 "$(status fsck.ext2 $part)"
mount -t ext2fs blk/${disk}p1 /mnt && {
	check 'ext4 kept it' "$(seq 1 50000 | cksum) 189 16777216" \
		"$(cksum < /mnt/seq.txt) $(ls /mnt/many | wc -l | tr -d ' ') $(size /mnt/big)"
	seq 1 20000 > /mnt/synced.txt
	sync
	crash ext2fs
}
fsck.ext2 -p $part > /dev/null 2>&1
check 'ext4 after a crash' "$part: clean|0" "$(last fsck.ext2 -p $part)"
mount -t ext2fs blk/${disk}p1 /mnt && {
	check 'ext4 kept what was synced' "$(seq 1 20000 | cksum)" "$(cksum < /mnt/synced.txt)"
	umount /mnt
}

cd / && rm -r "$dir"
echo "disktest: $failed failed"
