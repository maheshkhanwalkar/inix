#!/bin/sh
#
# Make an ext4 file system whose journal needs recovery, for make test.
#
#   mkjournal.sh OUT.gz
#
# Its file f reads "on the disk", and a transaction in the journal, not
# yet replayed, changes f's block to "from the journal": as Linux leaves
# a file system it has not checkpointed, after a crash.  So a mount that
# replays the journal (in memory, if read-only) shows the second, and
# one that does not, the first.  debugfs writes the transaction (jw).
#
set -eu

out=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

mkfs.ext4 -q -F -b 1024 -J size=1 -O ^metadata_csum,^orphan_file "$tmp/fs" 4M
printf 'on the disk\n' > "$tmp/f"
debugfs -w -R "write $tmp/f f" "$tmp/fs" > /dev/null 2>&1
block=$(debugfs -R "bmap f 0" "$tmp/fs" 2> /dev/null)
printf 'from the journal\n' > "$tmp/j"
truncate -s 1024 "$tmp/j"
printf 'jo\njw -b %s %s\njc\n' "$block" "$tmp/j" > "$tmp/cmds"
debugfs -w -f "$tmp/cmds" "$tmp/fs" > /dev/null 2>&1
dumpe2fs -h "$tmp/fs" 2> /dev/null | grep -q needs_recovery
gzip -9 -c "$tmp/fs" > "$out"
