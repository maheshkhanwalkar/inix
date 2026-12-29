#!/bin/sh
#
# port: build ports on Inix, and install them in /local.
#
#   port [-f] origin...             build, package and install them
#   port [-f] target origin...      or only so far (port.sh's targets)
#   port list                       the ports, and which are installed
#   port installed                  the packages installed
#   port [-f] sync [source]         bring the ports tree up to date
#   port outdated                   the packages whose ports are newer
#   port upgrade [name...]          build and install those (or all)
#
# sync takes the ports tree from where /etc/port.conf says: a git
# repository, if git (devel/git) is installed, or else a tarball of the
# source tree (by HTTP(S), or a file), whose ports/ replaces ours.  A
# tree that needs a newer system than this (its Mk/base-version, against
# uname -r) is refused, unless -f.  It is root's, as /src is.
#
# A front for the ports tree's Mk/port.sh (see ports/README.md), from
# /src/ports (or $PORTSDIR), with bmake.  Distfiles come from their
# sites.  Root keeps the distfiles, work and packages in the tree; other
# users build in ~/.ports, and install with sudo, which then runs only
# the step that puts a package in /local.  Building needs devel/llvm and
# devel/bmake (and configure scripts, awk), which CONFIG_IMAGE_PORTS_BUILD
# puts on the disk image.
#
set -eu

PORTSDIR=${PORTSDIR:-/src/ports}
MAKE=${MAKE:-bmake}
export PORTSDIR MAKE
PKGDB=/local/var/db/pkg
CONF=/etc/port.conf
SYNCDB=/var/db/port

die() { echo "port: $*" >&2; exit 1; }
msg() { echo "===> $*" >&2; }

usage() {
	echo "usage: port [-f] [target] origin..." >&2
	echo "       port list | installed | outdated" >&2
	echo "       port [-f] sync [source]" >&2
	echo "       port upgrade [name...]" >&2
	exit 2
}

# A setting of /etc/port.conf (the last line of it), or nothing.
conf_value() {
	[ -f "$CONF" ] && sed -n "s/^$1=//p" "$CONF" | tail -n 1
}

# Is version $1 older than $2 (numbers and dots: 0.1.10 after 0.1.9)?
older() {
	a=$1 b=$2
	while [ -n "$a$b" ]; do
		x=${a%%.*} y=${b%%.*}
		case $a in *.*) a=${a#*.} ;; *) a= ;; esac
		case $b in *.*) b=${b#*.} ;; *) b= ;; esac
		[ "${x:-0}" -lt "${y:-0}" ] && return 0
		[ "${x:-0}" -gt "${y:-0}" ] && return 1
	done
	return 1
}

# version, or version_revision when there is one.
full_version() {
	if [ "${2:-0}" = 0 ]; then echo "$1"; else echo "$1_$2"; fi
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
		printf '%-14s %s\n' "$(sed -n 's/^name //p' "$m")" \
			"$(full_version "$(sed -n 's/^version //p' "$m")" "$(sed -n 's/^revision //p' "$m")")"
	done
}

# The installed packages whose ports are of another version or revision
# (all, or those named): "name origin old new" lines.
outdated_list() {
	for m in "$PKGDB"/*/+MANIFEST; do
		[ -f "$m" ] || continue
		n=$(sed -n 's/^name //p' "$m")
		if [ $# -gt 0 ]; then
			case " $* " in *" $n "*) ;; *) continue ;; esac
		fi
		o=$(sed -n 's/^origin //p' "$m")
		old=$(full_version "$(sed -n 's/^version //p' "$m")" "$(sed -n 's/^revision //p' "$m")")
		if [ ! -f "$PORTSDIR/$o/recipe" ]; then
			echo "$n $o $old -"
			continue
		fi
		# (port.sh reads the recipe, which may work its version out:
		# devel/sysroot's is the system's.)
		new=$(sh "$PORTSDIR/Mk/port.sh" pkgname "$o" 2>/dev/null) || new=
		new=${new#"$n"-}
		[ -z "$new" ] || [ "$old" = "$new" ] || echo "$n $o $old $new"
	done
}

outdated() {
	list=$(outdated_list)
	if [ -z "$list" ]; then
		echo "The installed packages are up to date."
		return
	fi
	echo "$list" | while read -r n o old new; do
		if [ "$new" = - ]; then
			printf '%-14s %-12s (%s is no longer a port)\n' "$n" "$old" "$o"
		else
			printf '%-14s %-12s -> %s\n' "$n" "$old" "$new"
		fi
	done
}

# Build and install the outdated packages (or those of them named): each
# from a clean start, the old one staying installed if it fails.
upgrade() {
	list=$(outdated_list "$@")
	if [ -z "$list" ]; then
		echo "The installed packages are up to date."
		return
	fi
	done_list= failed=
	while read -r n o old new; do
		if [ "$new" = - ]; then
			echo "port: $n: $o is no longer a port: kept as it is" >&2
			continue
		fi
		msg "upgrading $n $old to $new"
		if sh "$PORTSDIR/Mk/port.sh" clean "$o" </dev/null &&
		    sh "$PORTSDIR/Mk/port.sh" install "$o" </dev/null; then
			done_list="$done_list $n"
		else
			failed="$failed $n"
		fi
	done <<EOF2
$list
EOF2
	[ -z "$done_list" ] || msg "upgraded:$done_list"
	[ -z "$failed" ] || die "failed (the old ones are still installed):$failed"
}

# Replace the ports tree with the one from source (or /etc/port.conf's).
sync_tree() {
	parent=$(dirname "$PORTSDIR")
	[ -e "$PORTSDIR" ] || mkdir -p "$PORTSDIR" 2>/dev/null || true
	[ -w "$parent" ] && [ -w "$PORTSDIR" ] || die "sync: only root may change $PORTSDIR"
	tmp=$(mktemp -d "$parent/.port-sync.XXXXXX")
	trap 'rm -rf "$tmp"' EXIT
	src=${1:-}
	git_url=$(conf_value git) branch=$(conf_value branch)
	if [ -z "$src" ] && [ -n "$git_url" ] && command -v git >/dev/null 2>&1; then
		# A shallow clone of the ports alone, kept for the next time.
		repo=$SYNCDB/git
		branch=${branch:-main}
		mkdir -p "$SYNCDB"
		if [ ! -d "$repo/.git" ]; then
			msg "cloning $git_url ($branch)"
			rm -rf "$repo"
			git clone -q --depth 1 --branch "$branch" --filter=blob:none --sparse \
				"$git_url" "$repo" && git -C "$repo" sparse-checkout set ports ||
				die "sync: cannot clone $git_url"
		else
			msg "fetching $git_url ($branch)"
			git -C "$repo" fetch -q --depth 1 origin "$branch" &&
				git -C "$repo" reset -q --hard FETCH_HEAD ||
				die "sync: cannot fetch $git_url"
		fi
		cp -R "$repo/ports" "$tmp/ports"
		from="$git_url $(git -C "$repo" rev-parse --short HEAD)"
	else
		src=${src:-$(conf_value tarball)}
		[ -n "$src" ] || die "sync: from where? (tarball= in $CONF, or name one)"
		case $src in
		http://*|https://*)
			msg "fetching $src"
			fetch -q -o "$tmp/tree.tgz" "$src" || die "sync: cannot fetch $src" ;;
		*)
			[ -f "$src" ] || die "sync: $src: no such file"
			cp "$src" "$tmp/tree.tgz" ;;
		esac
		(cd "$tmp" && gzip -dc tree.tgz | tar xf -) 2>/dev/null ||
			die "sync: $src is not a gzipped tarball"
		# Its ports/, at its top or under its one directory (as git
		# archive and GitHub's tarballs have it).
		for d in "$tmp"/ports "$tmp"/*/ports; do
			if [ -f "$d/Mk/port.sh" ]; then
				[ "$d" = "$tmp/ports" ] || mv "$d" "$tmp/ports"
				break
			fi
		done
		from="$src $(cksum -q -a sha256 "$tmp/tree.tgz" | cut -c 1-12)"
	fi
	[ -f "$tmp/ports/Mk/port.sh" ] || die "sync: there is no ports tree in it"

	# Option (b): the tree says what system it needs.
	need=$(cat "$tmp/ports/Mk/base-version" 2>/dev/null || echo 0)
	have=$(uname -r)
	if older "$have" "$need"; then
		[ "$force" = yes ] || die "sync: these ports need Inix $need or later, and this" \
			"is $have: upgrade the system first (sysupgrade(8)), or port -f sync"
		echo "port: warning: these ports need Inix $need or later; this is $have" >&2
	fi

	# In its place; root's distfiles, work and packages stay.
	mv "$PORTSDIR" "$tmp/old" || die "sync: cannot replace $PORTSDIR"
	mv "$tmp/ports" "$PORTSDIR"
	for d in distfiles work packages; do
		[ ! -e "$tmp/old/$d" ] || mv "$tmp/old/$d" "$PORTSDIR/"
	done
	mkdir -p "$SYNCDB"
	echo "$(date '+%Y-%m-%d %H:%M') $from" > "$SYNCDB/synced"
	msg "the ports tree is now from $from"
	outdated
}

flags= force=no
while getopts f c; do
	case $c in
	f) flags=-f force=yes ;;
	*) usage ;;
	esac
done
shift $((OPTIND - 1))
[ $# -ge 1 ] || usage
[ "$1" = sync ] || [ -f "$PORTSDIR/Mk/port.sh" ] ||
	die "no ports tree in $PORTSDIR (port sync gets one; or set PORTSDIR)"

case $1 in
list)      [ $# -eq 1 ] || usage; list; exit ;;
installed) [ $# -eq 1 ] || usage; installed; exit ;;
outdated)  [ $# -eq 1 ] || usage; outdated; exit ;;
sync)      [ $# -le 2 ] || usage; shift; sync_tree "$@"; exit ;;
upgrade)   target=upgrade; shift ;;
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
[ "$target" != upgrade ] || { upgrade "$@"; exit; }
exec sh "$PORTSDIR/Mk/port.sh" $flags "$target" "$@"
