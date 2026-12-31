#!/bin/sh
#
# Build a GPT disk image without root privileges.
#
#   mkimage.sh OUT ESP_MIB ESP_DIR [ROOT_MIB ROOT_DIR [OWNERS [FS]]]
#
# With DISK_MIB in the environment, the disk is that big, if that is
# bigger than its partitions need: the rest is left free.
# Partition 1 is a FAT32 EFI system partition filled from ESP_DIR.
# Partition 2 (optional), the root, is an ext2, ext3 or ext4 (FS, the
# default) file system filled from ROOT_DIR.
# Its files belong to root, whoever owns them here, except for those
# listed in the OWNERS file, one "path uid:gid" a line (path from the
# file system root); a directory's whole contents go with it.
#
set -eu

out=$1; esp_mib=$2; esp_dir=$3
root_mib=${4:-0}; root_dir=${5:-}; owners=${6:+$(realpath "$6")}; fs=${7:-ext4}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# 1 MiB in front for the GPT, 1 MiB at the end for the backup GPT.
total=$((1 + esp_mib + root_mib + 1))
[ "${DISK_MIB:-0}" -gt $total ] && total=$DISK_MIB
rm -f "$out"
truncate -s ${total}M "$out"

parted -s "$out" mklabel gpt \
	mkpart ESP fat32 1MiB $((1 + esp_mib))MiB set 1 esp on
if [ "$root_mib" -gt 0 ]; then
	parted -s "$out" mkpart root "$fs" $((1 + esp_mib))MiB $((1 + esp_mib + root_mib))MiB
fi

# EFI system partition.
mkfs.fat -F 32 -n INIX-ESP -C "$tmp/esp.img" $((esp_mib * 1024)) >/dev/null
mcopy -s -i "$tmp/esp.img" "$esp_dir"/* ::/
dd if="$tmp/esp.img" of="$out" bs=1M seek=1 conv=notrunc status=none

# The root partition.
if [ "$root_mib" -gt 0 ]; then
	mkfs.$fs -q -F -L inix-root -b 4096 -d "$root_dir" "$tmp/root.img" ${root_mib}M

	# mkfs copies our owners; set them with debugfs (no root needed).
	(
		cd "$root_dir"
		find . | sed 's|^\.||; s|^$|/|' | while read -r p; do
			echo "sif \"$p\" uid 0"
			echo "sif \"$p\" gid 0"
		done
		if [ -n "$owners" ]; then
			while read -r p owner; do
				find ".$p" | sed 's|^\.||' | while read -r q; do
					echo "sif \"$q\" uid ${owner%%:*}"
					echo "sif \"$q\" gid ${owner##*:}"
				done
			done < "$owners"
		fi
	) > "$tmp/owners.debugfs"
	debugfs -w -f "$tmp/owners.debugfs" "$tmp/root.img" >/dev/null 2>&1
	dd if="$tmp/root.img" of="$out" bs=1M seek=$((1 + esp_mib)) conv=notrunc status=none
fi
