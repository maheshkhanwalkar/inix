#!/bin/sh
#
# sysinstall: install the running system on another disk, all of it.
#
#   sysinstall [-y] disk
#
# The disk (blk/<disk>: sd0, nvme0n1, see lsblk) is made over: a new
# GPT with an EFI system partition (256 MiB, FAT) and a root (ext4, the
# rest of the disk).  The running system is copied onto them as it is:
# the root's files (the system, /etc, /local's packages, the homes,
# /src, /var) and /boot's (the loader, the kernel and the initrd, in
# \EFI\BOOT, where firmware looks on a disk with no boot entry of its
# own).  So the disk boots the same system, with its users, settings
# and keys; its /etc/fstab already names the disk booted from (blk/boot).
#
# Not copied: what is made up as it runs (/dev, /proc, /srv), what is
# mounted elsewhere (/mnt, and /boot, which comes from the ESP, below),
# /tmp's files and /var/run's.  The copy is made in a namespace of our
# own, without the unions mounted on the root's directories (/bin's of
# /local/bin), so that each directory is copied as it is on the disk.
#
# -y: do not ask, before making the disk over.  Root's.
#
set -eu

die() { echo "sysinstall: $*" >&2; exit 1; }
msg() { echo "===> $*"; }
usage() { echo "usage: sysinstall [-y] disk" >&2; exit 2; }

ESP_SIZE=256M
SKIP="boot dev mnt proc srv tmp lost+found"     # (made empty on the new root)

yes=no
while getopts y c; do
	case $c in
	y) yes=yes ;;
	*) usage ;;
	esac
done
shift $((OPTIND - 1))
[ $# -eq 1 ] || usage
disk=${1#/srv/blk/}
disk=${disk#blk/}
dev=/srv/blk/$disk
[ "$(id -u)" = 0 ] || die "only root may install the system"

# In a namespace of our own (once): our mounts, and the unions we take
# away, are ours alone.
if [ -z "${SYSINSTALL_NS:-}" ]; then
	export SYSINSTALL_NS=1
	if [ "$yes" = yes ]; then exec ns "$0" -y "$disk"; else exec ns "$0" "$disk"; fi
fi

# (The disk we run from cannot be made over: its root is mounted, so
# writing to any of it is refused, and gpt stops before changing it.)
[ -e "$dev" ] || die "$disk: no such disk (lsblk lists them)"
case $disk in
boot|bootp*) die "$disk is the disk the system runs from" ;;
*p[0-9]*) die "$disk is a partition: give the disk" ;;
esac
[ -d /boot/EFI ] || die "/boot is not mounted: there is no loader to copy"

if [ "$yes" != yes ]; then
	lsblk | grep "^$disk"
	echo "Everything on $disk will be lost."
	printf 'Type its name (%s) to make it over: ' "$disk"
	read -r answer || answer=
	[ "$answer" = "$disk" ] || die "nothing done"
fi

msg "partitioning $disk"
gpt create -f "$dev" || die "$disk is in use (the disk the system runs from?)"
gpt add -t efi -s $ESP_SIZE -l boot "$dev" > /dev/null
gpt add -l root "$dev" > /dev/null
[ -e "${dev}p1" ] && [ -e "${dev}p2" ] ||
	die "$disk's new partitions are not there (is something on it in use?)"

msg "making the file systems"
mkfs.fat -q -I -F 32 -n INIX-ESP "${dev}p1"
mkfs.ext2 -q -F -t ext4 -L inix-root "${dev}p2"

# Our view of the root as it is on the disk: no unions over it.
mount | tr -s ' ' | grep '^[^ ]* union ' | cut -d' ' -f1 | while read -r d; do
	umount "$d"
done
mount -t ext2fs "blk/${disk}p2" /mnt
trap 'umount /mnt/boot 2> /dev/null; umount /mnt 2> /dev/null' EXIT
mkdir /mnt/boot
mount -t msdosfs "blk/${disk}p1" /mnt/boot

msg "copying the system"
copy=
for f in /* /.[!.]*; do
	[ -e "$f" ] || [ -L "$f" ] || continue
	case " $SKIP " in *" ${f#/} "*) continue ;; esac
	copy="$copy ${f#/}"
done
# shellcheck disable=SC2086
tar -C / -cf - $copy | tar -C /mnt -xpf -
for d in $SKIP; do
	[ "$d" = lost+found ] || [ "$d" = boot ] || mkdir -p "/mnt/$d"
done
chmod 1777 /mnt/tmp
rm -rf /mnt/var/run/* /mnt/var/sysupgrade

msg "copying the loader and kernel"
cp -r /boot/* /mnt/boot/       # (FAT: no owners to keep)

umount /mnt/boot
umount /mnt
trap - EXIT
sync
msg "installed on $disk: remove the USB stick (or choose $disk in the firmware's" \
	"boot menu) and restart"
