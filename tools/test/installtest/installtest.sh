#!/bin/sh
# sysinstall(8): the running system onto the test disk, made over
# (installtest disk bootdisk: bootdisk the one we run from, by its own
# name), and what is on it checked.  Prints "installtest: N failed".

failed=0
check() {
	if [ "$2" != "$3" ]; then
		printf 'FAIL %s: expected [%s], got [%s]\n' "$1" "$2" "$3"
		failed=$((failed + 1))
	fi
}
status() {
	"$@" > /dev/null 2>&1 < /dev/null
	echo $?
}
# A file's mode and owner, as stat shows them.
owner() {
	stat "$1" | sed -n 's/.*\(Mode:.*\)/\1/p'
}

disk=${1:?usage: installtest disk bootdisk}
bootdisk=${2:?usage: installtest disk bootdisk}

# The disk we run from is refused, by either name, and left as it was.
check 'not the boot disk' 1 "$(status sysinstall -y boot)"
check 'not by its own name' 1 "$(status sysinstall -y $bootdisk)"
check 'not a partition' 1 "$(status sysinstall -y ${disk}p1)"
check 'the system still runs' yes "$([ -x /sbin/init ] && echo yes)"

# A union on /bin, as fstab mounts /local/bin's commands there.
mkdir -p /root/ub && echo unioned > /root/ub/unioned && mount -a /root/ub /bin
sysinstall -y $disk > /tmp/install.out 2>&1 < /dev/null
st=$?
said="===> installed on $disk: remove the USB stick (or choose $disk in the firmware's"
check 'install' "0|$said boot menu) and restart" "$st|$(tail -n 1 /tmp/install.out)"
check 'its partitions' "${disk}p1 efi|${disk}p2 linux|" \
	"$(lsblk | grep "^${disk}p" | tr -s ' ' | cut -d' ' -f1,4 | tr '\n' '|')"
check 'ext4, clean' 0 "$(status fsck.ext2 /srv/blk/${disk}p2)"

mount -r -t ext2fs blk/${disk}p2 /mnt && {
	check 'the system' same "$(cmp -s /sbin/init /mnt/sbin/init && echo same)"
	check 'its settings' same "$(cmp -s /etc/fstab /mnt/etc/fstab && echo same)"
	check '/bin as on the disk' 'yes|no' \
		"$([ -x /mnt/bin/sh ] && echo yes)|$([ -e /mnt/bin/unioned ] && echo yes || echo no)"
	home=$(ls -d /home/* | head -n 1)
	check 'a home, its owner' "$(owner $home)" "$(owner /mnt$home)"
	check 'root, its own' "$(owner /root)" "$(owner /mnt/root)"
	check '/tmp, empty' "$(printf 'Mode: 1777\tUid: 0\tGid: 0')|0" \
		"$(owner /mnt/tmp)|$(ls -A /mnt/tmp | wc -l | tr -d ' ')"
	check '/dev and /srv, empty' '0 0' \
		"$(ls -A /mnt/dev | wc -l | tr -d ' ') $(ls -A /mnt/srv | wc -l | tr -d ' ')"
	check 'the version' "$(cat /var/db/sysupgrade/version)" "$(cat /mnt/var/db/sysupgrade/version)"
	umount /mnt
}
mount -r -t msdosfs blk/${disk}p1 /mnt && {
	differ=$(cd /boot && find . -type f | while read -r f; do
		cmp -s "$f" "/mnt/$f" || echo "$f"
	done)
	check 'the loader and kernel' '|yes' \
		"$differ|$(ls /mnt/EFI/BOOT | grep -q '^BOOT.*\.EFI$' && echo yes)"
	umount /mnt
}

umount /bin
echo "installtest: $failed failed"
