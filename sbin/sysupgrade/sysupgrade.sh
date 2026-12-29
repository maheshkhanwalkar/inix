#!/bin/sh
#
# sysupgrade: upgrade the system in place, from a release's sets.
#
#   sysupgrade [-n] source
#
# source is a directory, or an http(s) URL of one, holding what the
# host's make dist made: base.tgz (/bin, /lib, /sbin, /share, /tests
# and /etc), boot.tgz (the ESP's loader, kernel and initrd), sysroot.tgz
# (devel/sysroot's package: the C library and headers that building on
# Inix uses), SHA256 and VERSION.  We
#
#   1. get them into /var/sysupgrade, and check them against SHA256;
#   2. install each file of /bin, /lib, /sbin, /share and /tests that
#      changed: a copy beside it, renamed over it, so that what runs
#      keeps the old one; and remove those the last release had and this
#      one does not (/var/db/sysupgrade/base.list);
#   3. merge /etc: a file the administrator did not change since the
#      last release (its copy in /var/db/sysupgrade/etc) gets the new
#      one; a file the release did not change stays; a file both changed
#      stays, with the new one beside it as file.new, to merge by hand;
#   4. if the sysroot is installed (in /local, for building on Inix),
#      put the release's in its place, as port(1) installs a package;
#   5. put the new loader, kernel and initrd in /boot, the old ones kept
#      as .old (loader.conf(5) boots them: kernel=inix.old);
#   6. note the new version; a reboot finishes it.
#
# -n says what would change, and changes nothing.  Root's.  The rest of
# /local, the homes, /var and /src are not touched (port(1) upgrades
# the ports).
#
set -eu

STAGE=/var/sysupgrade
DB=/var/db/sysupgrade
PARTS="bin lib sbin share tests"
SYSROOT_DB=/local/var/db/pkg/inix-sysroot     # (the package installed)

die() { echo "sysupgrade: $*" >&2; exit 1; }
msg() { echo "===> $*"; }

dry=no
while getopts n c; do
	case $c in
	n) dry=yes ;;
	*) echo "usage: sysupgrade [-n] source" >&2; exit 2 ;;
	esac
done
shift $((OPTIND - 1))
[ $# -eq 1 ] || { echo "usage: sysupgrade [-n] source" >&2; exit 2; }
src=${1%/}
[ "$(id -u)" = 0 ] || die "only root may upgrade the system"
[ -d /boot/inix ] || die "/boot is not mounted: the kernel could not be upgraded"

# Run a command that changes the system, or say it would.
do_() {
	if [ "$dry" = yes ]; then echo "would: $*"; else "$@"; fi
}

# ---------------------------------------------------------- the sets

get() {
	case $src in
	http://*|https://*) fetch -q -o "$STAGE/$1" "$src/$1" || die "cannot fetch $src/$1" ;;
	*) [ -f "$src/$1" ] || die "$src/$1: no such file"; cp "$src/$1" "$STAGE/$1" ;;
	esac
}

rm -rf "$STAGE"
mkdir -p "$STAGE"
get VERSION
get SHA256
# The sysroot only where it is installed, and if the release has one.
sets="base.tgz boot.tgz"
if [ -f "$SYSROOT_DB/+CONTENTS" ] && grep -q "^SHA256 (sysroot.tgz) = " "$STAGE/SHA256"; then
	sets="$sets sysroot.tgz"
fi
for f in $sets; do
	get "$f"
	want=$(sed -n "s/^SHA256 ($f) = //p" "$STAGE/SHA256")
	[ -n "$want" ] || die "SHA256 has no digest for $f"
	[ "$(cksum -q -a sha256 "$STAGE/$f")" = "$want" ] || die "$f is damaged: its digest is not SHA256's"
done
# Unpacked, the sets take a few times their size: is there room?
need=4096
for f in $sets; do
	need=$((need + $(gzip -dc "$STAGE/$f" | wc -c) / 1024))
done
set -- $(df "$STAGE" | tail -n 1)
eval avail=\${$(($# - 2))}            # (KiB; the third column from the end)
[ "$avail" -ge "$need" ] || die "$STAGE has $((avail / 1024)) MiB free, and unpacking the sets needs $((need / 1024)) MiB"
mkdir "$STAGE/base" "$STAGE/boot"
(cd "$STAGE/base" && gzip -dc ../base.tgz | tar xf -) || die "base.tgz: cannot unpack it"
(cd "$STAGE/boot" && gzip -dc ../boot.tgz | tar xf -) || die "boot.tgz: cannot unpack it"
rm -f "$STAGE/base.tgz" "$STAGE/boot.tgz"
old=$(cat "$DB/version" 2>/dev/null || uname -r)
new=$(cat "$STAGE/VERSION")
msg "upgrading from $old to $new"

# From here the system changes.  Stopped part way (a full disk, say),
# it is part old and part new: running sysupgrade again finishes it, as
# it installs only what still differs.
trap '[ $? = 0 ] || echo "sysupgrade: stopped part way: run it again to finish" >&2' EXIT

# ---------------------------------------------------------- the base

# Is the installed $1 other than the new one (or not there)?
differs() {
	if [ ! -e "/$1" ] && [ ! -L "/$1" ]; then
		return 0
	elif [ -L "$STAGE/base/$1" ]; then
		[ ! -L "/$1" ] || [ "$(readlink "/$1")" != "$(readlink "$STAGE/base/$1")" ]
	else
		[ -L "/$1" ] || ! cmp -s "/$1" "$STAGE/base/$1"
	fi
}

# Put the new $1 in place: a copy beside it, renamed over it.
install_file() {
	mkdir -p "$(dirname "/$1")"
	rm -f "/$1.sysupgrade"
	if [ -L "$STAGE/base/$1" ]; then
		ln -s "$(readlink "$STAGE/base/$1")" "/$1.sysupgrade"
	else
		cp -p "$STAGE/base/$1" "/$1.sysupgrade"
	fi
	mv -f "/$1.sysupgrade" "/$1"
}

(cd "$STAGE/base" && find $PARTS ! -type d | LC_ALL=C sort) > "$STAGE/base.list"
n=0
while read -r f; do
	if differs "$f"; then
		do_ install_file "$f"
		n=$((n + 1))
	fi
done < "$STAGE/base.list"
msg "$n files of the system changed"
if [ -f "$DB/base.list" ]; then
	LC_ALL=C sort -u "$DB/base.list" | while read -r f; do
		grep -qxF "$f" "$STAGE/base.list" || [ ! -e "/$f" ] || echo "$f"
	done > "$STAGE/removed"
	while read -r f; do
		do_ rm -f "/$f"
	done < "$STAGE/removed"
	msg "$(wc -l < "$STAGE/removed" | tr -d ' ') files no longer in the system removed"
fi

# ---------------------------------------------------------- /etc

# Three ways: cur (/etc), was (the last release's), new (this one's).
conflicts=
(cd "$STAGE/base" && find etc ! -type d | LC_ALL=C sort) > "$STAGE/etc.list"
while read -r f; do
	cur=/$f was=$DB/$f rel=$STAGE/base/$f
	if [ -e "$cur" ] && cmp -s "$cur" "$rel"; then
		continue                        # (the same already)
	elif [ ! -e "$cur" ] && [ ! -e "$was" ]; then
		do_ install_file "$f"           # new in this release
		echo "  added $cur"
	elif [ ! -e "$cur" ]; then
		continue                        # removed by the administrator: stays so
	elif [ -e "$was" ] && cmp -s "$cur" "$was"; then
		do_ install_file "$f"           # not changed here: the new one
		echo "  updated $cur"
	elif [ -e "$was" ] && cmp -s "$rel" "$was"; then
		continue                        # changed here, not in the release
	else
		do_ cp -p "$rel" "$cur.new"     # changed in both: by hand
		conflicts="$conflicts $cur"
	fi
done < "$STAGE/etc.list"
# Those the release dropped, if not changed here.
if [ -d "$DB/etc" ]; then
	(cd "$DB" && find etc ! -type d | LC_ALL=C sort) | while read -r f; do
		if [ ! -e "$STAGE/base/$f" ] && [ -e "/$f" ] && cmp -s "/$f" "$DB/$f"; then
			do_ rm -f "/$f"
			echo "  removed /$f"
		fi
	done
fi

# ---------------------------------------------------------- the sysroot

# Remove the installed sysroot's files (+CONTENTS lists them) and the
# directories they leave empty; unpack the new one; register it.
install_sysroot() {
	sed 's/^[a-z]* [^ ]* //' "$SYSROOT_DB/+CONTENTS" | while read -r f; do
		rm -f "/local/$f"
		d=$(dirname "$f")
		while [ "$d" != . ] && rmdir "/local/$d" 2>/dev/null; do
			d=$(dirname "$d")
		done
	done
	(cd /local && gzip -dc "$STAGE/sysroot.tgz" | tar xf -)
	mv /local/+MANIFEST /local/+CONTENTS "$SYSROOT_DB/"
}

if [ -f "$STAGE/sysroot.tgz" ]; then
	mkdir "$STAGE/sysroot"
	(cd "$STAGE/sysroot" && gzip -dc ../sysroot.tgz | tar xf - +MANIFEST +CONTENTS) ||
		die "sysroot.tgz: cannot unpack it"
	if ! cmp -s "$STAGE/sysroot/+CONTENTS" "$SYSROOT_DB/+CONTENTS"; then
		had=$(sed -n 's/^version //p' "$SYSROOT_DB/+MANIFEST")
		do_ install_sysroot
		echo "  /local/sysroot, the C library for building on Inix ($had to $new)"
	fi
fi

# ---------------------------------------------------------- /boot

(cd "$STAGE/boot" && find . -type f | sed 's|^\./||' | LC_ALL=C sort) | while read -r f; do
	if [ -f "/boot/$f" ] && cmp -s "/boot/$f" "$STAGE/boot/$f"; then
		continue
	fi
	# The old one kept (the FAT has no rename over a file: by steps).
	[ ! -f "/boot/$f" ] || do_ cp "/boot/$f" "/boot/$f.old"
	do_ cp "$STAGE/boot/$f" "/boot/$f.new"
	do_ rm -f "/boot/$f"
	do_ mv "/boot/$f.new" "/boot/$f"
	echo "  /boot/$f (the old one: /boot/$f.old)"
done

# ---------------------------------------------------------- done

if [ "$dry" = no ]; then
	mkdir -p "$DB"
	rm -rf "$DB/etc"
	cp -Rp "$STAGE/base/etc" "$DB/etc"
	cp "$STAGE/base.list" "$DB/base.list"
	echo "$new" > "$DB/version"
	rm -rf "$STAGE"
	sync
fi
for c in $conflicts; do
	echo "sysupgrade: $c was changed here and in the release: merge $c.new into it by hand" >&2
done
if [ "$dry" = yes ]; then
	msg "nothing was changed (-n)"
else
	msg "the system is $new: reboot to run it"
fi
