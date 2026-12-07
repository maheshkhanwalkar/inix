#!/bin/sh
#
# Build a GPT disk image without root privileges.
#
#   mkimage.sh OUT ESP_MIB ESP_DIR [DATA_MIB DATA_DIR]
#
# Partition 1 is a FAT32 EFI system partition filled from ESP_DIR.
# Partition 2 (optional) is an ext2 file system filled from DATA_DIR.
#
set -eu

out=$1; esp_mib=$2; esp_dir=$3
data_mib=${4:-0}; data_dir=${5:-}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# 1 MiB in front for the GPT, 1 MiB at the end for the backup GPT.
total=$((1 + esp_mib + data_mib + 1))
rm -f "$out"
truncate -s ${total}M "$out"

parted -s "$out" mklabel gpt \
	mkpart ESP fat32 1MiB $((1 + esp_mib))MiB set 1 esp on
if [ "$data_mib" -gt 0 ]; then
	parted -s "$out" mkpart data ext2 $((1 + esp_mib))MiB $((1 + esp_mib + data_mib))MiB
fi

# EFI system partition.
mkfs.fat -F 32 -n INIX-ESP -C "$tmp/esp.img" $((esp_mib * 1024)) >/dev/null
mcopy -s -i "$tmp/esp.img" "$esp_dir"/* ::/
dd if="$tmp/esp.img" of="$out" bs=1M seek=1 conv=notrunc status=none

# Data partition.
if [ "$data_mib" -gt 0 ]; then
	mkfs.ext2 -q -F -L inix-data -b 1024 -d "$data_dir" "$tmp/data.img" ${data_mib}M
	dd if="$tmp/data.img" of="$out" bs=1M seek=$((1 + esp_mib)) conv=notrunc status=none
fi
