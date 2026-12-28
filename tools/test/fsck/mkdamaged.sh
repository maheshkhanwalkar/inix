#!/bin/sh
#
# Make an ext2 file system with damage fsck.ext2 does not repair, for
# make test.
#
#   mkdamaged.sh OUT.gz
#
# Files a and b share a block (b's first is a's), and the superblock
# says damage was found (state: valid, errors), as ext2fs leaves it
# when it finds some: so fsck.ext2 -p checks it, and leaves errors (4).
# debugfs makes the damage.
#
set -eu

out=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

mkfs.ext2 -q -F -b 1024 -O ^metadata_csum,^dir_index "$tmp/fs" 4M
printf 'file a\n' > "$tmp/a"
printf 'file b\n' > "$tmp/b"
debugfs -w -R "write $tmp/a a" "$tmp/fs" > /dev/null 2>&1
debugfs -w -R "write $tmp/b b" "$tmp/fs" > /dev/null 2>&1
block=$(debugfs -R "bmap a 0" "$tmp/fs" 2> /dev/null)
printf 'sif b block[0] %s\nssv state 3\n' "$block" > "$tmp/cmds"
debugfs -w -f "$tmp/cmds" "$tmp/fs" > /dev/null 2>&1
dumpe2fs -h "$tmp/fs" 2> /dev/null | grep -q 'state: *clean with errors'
gzip -9 -c "$tmp/fs" > "$out"
