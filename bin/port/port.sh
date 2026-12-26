#!/bin/sh
#
# port: build ports on Inix, and install them in /local.
#
#   port [-f] origin...             build, package and install them
#   port [-f] target origin...      or only so far (port.sh's targets)
#   port list                       the ports, and which are installed
#   port installed                  the packages installed
#
# A front for the ports tree's Mk/port.sh (see ports/README.md), from
# /data/src/ports (or $PORTSDIR), with bmake.  Distfiles come from their
# sites.  Root keeps the distfiles, work and packages in the tree; other
# users build in ~/.ports, and install with sudo, which then runs only
# the step that puts a package in /local.  Building needs devel/llvm and
# devel/bmake (and configure scripts, awk), which CONFIG_IMAGE_PORTS_BUILD
# puts on the disk image.
#
set -eu

PORTSDIR=${PORTSDIR:-/data/src/ports}
MAKE=${MAKE:-bmake}
export PORTSDIR MAKE
PKGDB=/local/var/db/pkg

die() { echo "port: $*" >&2; exit 1; }

usage() {
	echo "usage: port [-f] [target] origin..." >&2
	echo "       port list | installed" >&2
	exit 2
}

# A recipe's value of a variable (name=lua, comment="...").
recipe_value() {
	sed -n "s/^$2=\"\{0,1\}\([^\"]*\)\"\{0,1\}\$/\1/p" "$1" | head -n 1
}

list() {
	for r in "$PORTSDIR"/*/*/recipe; do
		[ -f "$r" ] || continue
		o=${r#"$PORTSDIR"/}
		o=${o%/recipe}
		mark=' '
		[ -f "$PKGDB/$(recipe_value "$r" name)/+MANIFEST" ] && mark='*'
		printf '%s %-22s %s\n' "$mark" "$o" "$(recipe_value "$r" comment)"
	done
	echo "(* installed)"
}

installed() {
	for m in "$PKGDB"/*/+MANIFEST; do
		[ -f "$m" ] || continue
		printf '%-14s %s\n' "$(sed -n 's/^name //p' "$m")" "$(sed -n 's/^version //p' "$m")"
	done
}

[ -f "$PORTSDIR/Mk/port.sh" ] || die "no ports tree in $PORTSDIR (set PORTSDIR)"

flags=
while getopts f c; do
	case $c in
	f) flags=-f ;;
	*) usage ;;
	esac
done
shift $((OPTIND - 1))
[ $# -ge 1 ] || usage

case $1 in
list)      [ $# -eq 1 ] || usage; list; exit ;;
installed) [ $# -eq 1 ] || usage; installed; exit ;;
*/*)       target=install ;;            # origins alone
*)         target=$1; shift; [ $# -ge 1 ] || usage ;;
esac

# What builds wants the compiler, make and awk (configure scripts'); the
# rest does not.
case $target in
fetch|checksum|makesum|deinstall|clean|pkgname) ;;
*)
	command -v cc >/dev/null 2>&1 && command -v "$MAKE" >/dev/null 2>&1 &&
	    command -v awk >/dev/null 2>&1 ||
		die "building ports needs devel/llvm, devel/bmake and" \
		    "lang/onetrue-awk in /local:" \
		    "on the host, set CONFIG_IMAGE_PORTS_BUILD (make menuconfig," \
		    "Disk image) and make the image again"
	;;
esac
exec sh "$PORTSDIR/Mk/port.sh" $flags "$target" "$@"
