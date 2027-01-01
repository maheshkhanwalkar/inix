#!/bin/sh
#
# port.sh: build ports into packages, and install packages.
#
#   port.sh [-f] target origin...
#
# An origin is a port's directory, category/name (lang/lua), holding its
# recipe (see ports/README.md), its distinfo, and patches/*.patch.  The
# targets, each doing those before it as needed:
#
#   fetch       get the distfiles, into $DISTDIR (from $MASTER_SITE_OVERRIDE
#               first, if set: a mirror of them, by name)
#   checksum    check them against distinfo
#   extract     unpack them, into $WRKDIRPREFIX/<origin>
#   patch       apply patches/*.patch, in order, with patch -p1
#   configure   configure (by the recipe's style: configure, cmake, meson, make)
#   build       build
#   stage       install into the work directory's stage/ (with DESTDIR)
#   package     make $PKGDIR/<name>-<version>.tgz (if not newer than the port)
#   install     install the package into $DESTBASE (default: $LOCALBASE),
#               registering it in $DESTBASE/var/db/pkg/<name>, in place
#               of the one installed before (another version, say), and
#               its run_depends first
#   deinstall   remove the package installed in $DESTBASE
#   clean       remove the work directory
#   makesum     write distinfo from the distfiles fetched
#   installed   exit 0 if the port's version (and revision) is installed
#               in $DESTBASE
#   pkgname     print <name>-<version>
#
# and two that read no recipe, for packages made already:
#
#   add         port.sh add file...: install packages into $DESTBASE
#   delete      port.sh delete name...: remove installed packages
#
# -f forces package to build again (a port changed since it was staged
# is staged again without).  Before configuring, the port's
# depends are packaged and installed into $LOCALBASE, where it finds them.
#
# Anyone may build.  If the tree may not be written, the distfiles, work
# and packages are the user's own, in ~/.ports; packages are root's
# whoever made them.  Where $DESTBASE may not be written (/local, to a
# user), install and deinstall run add and delete as root, with $SU_CMD
# (sudo): nothing else does, and no recipe is read as root.
#
# Built on the host (cross), with the SDK ($SDK, from make sdk), packages
# are for Inix's machine, and $LOCALBASE is the SDK itself, which is laid
# out as /local is; on Inix (native), the tools are /local's.  Either way
# packages install under $PREFIX, /local.
#
set -eu

PORTSDIR=${PORTSDIR:-$(cd "$(dirname "$0")/.." && pwd)}
if [ -w "$PORTSDIR" ]; then
	ours=$PORTSDIR
else
	[ -n "${HOME:-}" ] || { echo "port.sh: no HOME, for ~/.ports" >&2; exit 1; }
	ours=$HOME/.ports
fi
DISTDIR=${DISTDIR:-$ours/distfiles}
WRKDIRPREFIX=${WRKDIRPREFIX:-$ours/work}
PKGDIR=${PKGDIR:-$ours/packages}
SU_CMD=${SU_CMD:-sudo}
PREFIX=/local
JOBS=${JOBS:-$( (nproc || sysctl -n hw.ncpu) 2>/dev/null || echo 2)}

msg() { echo "===> $*" >&2; }
die() { echo "port.sh: $*" >&2; exit 1; }

# ---------------------------------------------------------- the toolchain

if [ -n "${SDK:-}" ]; then
	MODE=cross
	SDK=$(cd "$SDK" && pwd)
	cfg=$(ls "$SDK"/bin/*.cfg 2>/dev/null | head -n 1)
	[ -n "$cfg" ] || die "$SDK: no SDK (make sdk)"
	TRIPLE=$(basename "$cfg" .cfg)
	LOCALBASE=${LOCALBASE:-$SDK}
	t=$SDK/bin/$TRIPLE
	CC=$t-clang CXX=$t-clang++ CPP="$t-clang -E" LD=$t-ld
	AR=$t-ar RANLIB=$t-ranlib NM=$t-nm STRIP=$t-strip OBJCOPY=$t-objcopy
	OBJDUMP=$t-objdump READELF=$t-readelf
	HOST_CC=${HOST_CC:-cc}		# (for programs run while building)
	HOST_CXX=${HOST_CXX:-c++}
	BUILD_TRIPLE=$($HOST_CC -dumpmachine)
	# (The host's msgfmt finds the ITS rules the depends installed, for
	# translating their kinds of XML: polkit's policies, GSettings'.)
	export GETTEXTDATADIRS="$LOCALBASE/share/gettext${GETTEXTDATADIRS:+:$GETTEXTDATADIRS}"
else
	MODE=native
	[ "$(uname -s)" = Inix ] || die "set SDK to build on another system (make sdk)"
	# (Without a compiler there is no building, but pkgname, add and
	# delete still go: port outdated uses pkgname.)
	TRIPLE=$(cc -dumpmachine 2>/dev/null) || TRIPLE=none-inix-linux-musl
	BUILD_TRIPLE=$TRIPLE
	LOCALBASE=${LOCALBASE:-$PREFIX}
	CC=cc CXX=c++ CPP="cc -E" LD=ld AR=ar RANLIB=ranlib NM=nm STRIP=strip HOST_CC=cc HOST_CXX=c++
	OBJCOPY=objcopy OBJDUMP=objdump READELF=readelf
fi
ARCH=${TRIPLE%%-*}		# (x86_64, aarch64: the compiler's name for it)
case $ARCH in			# (amd64, arm64: Inix's, uname -m)
x86_64) MACHINE=amd64 ;;
aarch64) MACHINE=arm64 ;;
*) MACHINE=$ARCH ;;
esac
CFLAGS=${CFLAGS:--O2}
CXXFLAGS=${CXXFLAGS:-$CFLAGS}
MAKE=${MAKE:-make}
export CC CXX CPP LD AR RANLIB NM STRIP OBJCOPY OBJDUMP READELF CFLAGS CXXFLAGS

sha256() {
	if command -v sha256sum >/dev/null 2>&1; then
		sha256sum "$1" | sed 's/ .*//'
	else
		cksum -q -a sha256 "$1"
	fi
}

fetch_url() {
	if command -v curl >/dev/null 2>&1; then
		curl -fsSL --retry 2 -o "$2" "$1"
	else
		fetch -q -o "$2" "$1"
	fi
}

# ---------------------------------------------------------- a port

# Read origin's recipe, and work out its directories.
load() {
	origin=$1
	portdir=$PORTSDIR/$origin
	[ -f "$portdir/recipe" ] || die "$origin: no such port"
	name= version= revision=0 comment= license= www= distfiles= wrksrc=
	depends= run_depends= style=configure configure_args= cmake_args= meson_args= libraries=static
	meson_properties= rust= cargo_args= vm= python= zig_deps= zig_args=
	make_args= make_target= install_target=install configure_env= extract_only=
	unset -f post_patch pre_configure do_configure post_configure do_build \
		do_install post_install 2>/dev/null || true
	. "$portdir/recipe"
	[ -n "$name" ] && [ -n "$version" ] || die "$origin: no name or version"
	pkgname=$name-$version
	[ "$revision" = 0 ] || pkgname=${pkgname}_$revision
	wrkdir=$WRKDIRPREFIX/$origin
	wrksrc=$wrkdir/${wrksrc:-$name-$version}
	stagedir=$wrkdir/stage
	builddir=$wrkdir/build
	pkgfile=$PKGDIR/$pkgname.tgz
}

done_() { [ -f "$wrkdir/.$1_done" ]; }
mark() { touch "$wrkdir/.$1_done"; }

# A distfile's name: its URL's last part, or what follows a '#' (which
# is not sent): for sites that name an archive by its version alone.
distfile_name() {
	case $1 in
	*#*) echo "${1##*#}" ;;
	*)   basename "${1%%\?*}" ;;
	esac
}

# Each distfile, from $MASTER_SITE_OVERRIDE (a mirror of distfiles, by
# their names) if set, else from its URL.
phase_fetch() {
	mkdir -p "$DISTDIR"
	for url in $distfiles $zig_deps; do
		f=$(distfile_name "$url")
		[ -f "$DISTDIR/$f" ] && continue
		msg "fetching $f"
		for u in ${MASTER_SITE_OVERRIDE:+"${MASTER_SITE_OVERRIDE%/}/$f"} "${url%%#*}"; do
			fetch_url "$u" "$DISTDIR/$f.part" && mv "$DISTDIR/$f.part" "$DISTDIR/$f" &&
				break
		done
		[ -f "$DISTDIR/$f" ] || die "$f: cannot fetch $url"
	done
}

phase_checksum() {
	phase_fetch
	[ -z "$distfiles" ] || [ -f "$portdir/distinfo" ] ||
		die "$origin: no distinfo (port.sh makesum $origin)"
	for url in $distfiles $zig_deps; do
		f=$(distfile_name "$url")
		want=$(sed -n "s/^SHA256 ($f) = //p" "$portdir/distinfo")
		[ -n "$want" ] || die "$f: not in distinfo"
		got=$(sha256 "$DISTDIR/$f")
		[ "$got" = "$want" ] || die "$f: checksum mismatch (got $got)"
	done
}

phase_makesum() {
	phase_fetch
	: > "$portdir/distinfo"
	for url in $distfiles $zig_deps; do
		f=$(distfile_name "$url")
		echo "SHA256 ($f) = $(sha256 "$DISTDIR/$f")" >> "$portdir/distinfo"
		echo "SIZE ($f) = $(wc -c < "$DISTDIR/$f" | tr -d ' ')" >> "$portdir/distinfo"
	done
}

# A tar on standard input, into the work directory: all of it, or the
# recipe's extract_only (the paths in it that the port needs).
untar() {
	(cd "$wrkdir" && tar xf - $extract_only)
}

# Have the port's patches, or its files (for post_patch), changed since
# they were applied?  Then its source is extracted and patched again.
patches_newer() {
	done_ patch && [ -n "$(find "$portdir/patches" "$portdir/files" \
	    -newer "$wrkdir/.patch_done" -print 2>/dev/null | head -n 1)" ]
}

phase_extract() {
	done_ extract && return
	phase_checksum
	rm -rf "$wrkdir" && mkdir -p "$wrkdir"
	for url in $distfiles; do
		f=$(distfile_name "$url")
		msg "extracting $f"
		case $f in
		*.tar.gz|*.tgz)   gzip -dc "$DISTDIR/$f" | untar ;;
		*.tar.xz|*.txz)   xz -dc "$DISTDIR/$f" | untar ;;
		*.tar.bz2|*.tbz2) bzip2 -dc "$DISTDIR/$f" | untar ;;
		*.tar)            untar < "$DISTDIR/$f" ;;
		*)                cp "$DISTDIR/$f" "$wrkdir/" ;;
		esac
	done
	# A port of Inix's own has no distfiles: its files/ is its source
	# (if it has one: devel/sysroot's is the SDK's, copied at install).
	if [ -z "$distfiles" ] && [ -d "$portdir/files" ]; then
		mkdir -p "$wrksrc" && cp -R "$portdir/files/." "$wrksrc/"
	fi
	mark extract
}

phase_patch() {
	done_ patch && return
	phase_extract
	for p in "$portdir"/patches/*.patch; do
		[ -f "$p" ] || continue
		msg "applying $(basename "$p")"
		patch -s -p1 -d "$wrksrc" -i "$p" || die "$(basename "$p") did not apply"
	done
	if command -v post_patch >/dev/null 2>&1; then (cd "$wrksrc" && post_patch); fi
	mark patch
}

# Build dependencies: packaged, and installed into LOCALBASE.
phase_depends() {
	for dep in $depends; do
		if ! DESTBASE=$LOCALBASE sh "$SELF" installed "$dep"; then
			msg "$origin needs $dep"
			DESTBASE=$LOCALBASE sh "$SELF" install "$dep"
		fi
	done
}

# A CMake toolchain file, for cross builds.
cmake_toolchain() {
	cat > "$wrkdir/toolchain.cmake" <<-EOF
	set(CMAKE_SYSTEM_NAME Linux)
	set(CMAKE_SYSTEM_PROCESSOR $ARCH)
	set(CMAKE_C_COMPILER $CC)
	set(CMAKE_CXX_COMPILER $CXX)
	set(CMAKE_ASM_COMPILER $CC)
	set(CMAKE_AR $AR CACHE FILEPATH "")
	set(CMAKE_RANLIB $RANLIB CACHE FILEPATH "")
	set(CMAKE_NM $NM CACHE FILEPATH "")
	set(CMAKE_STRIP $STRIP CACHE FILEPATH "")
	set(CMAKE_OBJCOPY $OBJCOPY CACHE FILEPATH "")
	set(CMAKE_FIND_ROOT_PATH $LOCALBASE $LOCALBASE/sysroot)
	set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
	set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
	set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
	set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
	EOF
}

# pkg-config for cross builds: the SDK's .pc files alone (the ports',
# and the system's own in the sysroot: libudev, libseat), whose /local
# paths are where they sit in the SDK (--define-prefix: the prefix from
# where the file is).  The SDK's lib, which its compiler searches anyway,
# is a system directory: left out of -L (whatever Meson asks: it sets
# PKG_CONFIG_ALLOW_SYSTEM_LIBS), its libraries are -lname, not paths to
# files, which Meson would give a build rpath for.  (For a machine it
# cannot run, Meson leaves an empty -rpath instead, which swallows the
# next argument: Meson 1.13.)
#
# A variable of iso-codes or x11, though, names where a program looks
# when it runs (iso-codes' prefix for its XML, x11's xlocaledir for the
# Compose tables), never a file the build reads: asked for one, the
# wrapper gives the /local path of the .pc file itself.
pkg_config_wrapper() {
	cat > "$wrkdir/pkg-config" <<-EOF
	#!/bin/sh
	# (Of PKG_CONFIG_PATH, only the port's own: a build's uninstalled .pc files.)
	keep=
	IFS=:
	for d in \$PKG_CONFIG_PATH; do
		case \$d in $wrkdir/*) keep=\${keep:+\$keep:}\$d ;; esac
	done
	unset IFS
	var= run= prefix=--define-prefix
	for a; do
		case \$a in
		--variable*) var=1 ;;
		iso-codes|x11) run=1 ;;
		esac
	done
	[ -n "\$var" ] && [ -n "\$run" ] && prefix=
	PKG_CONFIG_LIBDIR=$LOCALBASE/lib/pkgconfig:$LOCALBASE/share/pkgconfig:$LOCALBASE/sysroot/usr/lib/pkgconfig \\
	PKG_CONFIG_SYSTEM_LIBRARY_PATH=$LOCALBASE/lib \\
	PKG_CONFIG_PATH=\$keep exec env -u PKG_CONFIG_ALLOW_SYSTEM_LIBS \\
	    pkg-config \$prefix --static "\$@"
	EOF
	chmod +x "$wrkdir/pkg-config"
}

# Cargo's settings for building Rust for Inix, which Rust knows as
# Linux with musl (<arch>-unknown-linux-musl): linked by the SDK's
# compiler against libc.so, not statically with Rust's own musl
# (-crt-static, link-self-contained=no), and with Rust's LLVM unwinder
# linked in for libgcc_s (make host-tools); C compiled by build scripts
# (the cc crate) with the SDK, position independent, and their
# pkg-config the SDK's.  Crates
# come from crates.io, by Cargo.lock's checksums, into a cache with the
# distfiles.  For style=cargo, and a recipe's rust=yes (Meson running
# Cargo, say).
uses_rust() { [ "$style" = cargo ] || [ "$rust" = yes ]; }

# Zig (style=zig), the host's (make host-tools: patched for Inix), built
# across alone.  The recipe's zig_deps are the packages its build.zig.zon
# names (by their URLs: Zig knows a package by what is in it, so an
# archive of a git commit is that commit's package), fetched and checked
# as the distfiles are.  The build is offline (--system), and finds each
# package unpacked in a directory of its name, its hash, which zig fetch
# tells (zig_unpack).  Zig's libc file names the SDK's sysroot, for what
# is built for Inix (the host's C library is still what the build's own
# programs link: the patch), with LLVM's crtbegin.o and crtend.o for the
# ones it wants, under both names (S: for a shared library or a PIE); the
# libraries the ports installed are found in the SDK (--search-prefix),
# and through its pkg-config.
uses_zig() { [ "$style" = zig ]; }

# Unpack the package $1 (its hash) from Zig's cache into zig-pkg.  Zig
# keeps the archive as it came, under a directory of the hash, and uses
# what is inside a single top directory when there is one.
zig_unpack() {
	t=$ZIG_GLOBAL_CACHE_DIR/p/$1.tar.gz strip=1
	tops=$(tar tzf "$t" | cut -d/ -f2 | sort -u | wc -l)
	[ "$tops" = 1 ] && tar tzf "$t" | grep -q '^[^/]*/[^/]*/.' && strip=2
	rm -rf "$wrkdir/zig-pkg/$1" && mkdir -p "$wrkdir/zig-pkg/$1"
	tar xzf "$t" -C "$wrkdir/zig-pkg/$1" --strip-components=$strip ||
		die "$origin: cannot unpack the Zig package $1"
}

zig_env() {
	[ $MODE = cross ] || die "$origin: Zig ports are built with the SDK"
	command -v zig > /dev/null || die "$origin: no Zig (make host-tools)"
	pkg_config_wrapper
	export ZIG_GLOBAL_CACHE_DIR=$wrkdir/zig-cache ZIG_LOCAL_CACHE_DIR=$wrkdir/zig-cache/local
	export PKG_CONFIG=$wrkdir/pkg-config
	rt=$(ls -d "$SDK"/lib/clang/*/lib/"$TRIPLE" | head -n 1)
	mkdir -p "$wrkdir/zig-crt"
	for s in "" S; do
		ln -sf "$rt/clang_rt.crtbegin.o" "$wrkdir/zig-crt/crtbegin$s.o"
		ln -sf "$rt/clang_rt.crtend.o" "$wrkdir/zig-crt/crtend$s.o"
	done
	cat > "$wrkdir/zig-libc.txt" <<-EOF
	include_dir=$SDK/sysroot/usr/include
	sys_include_dir=$SDK/sysroot/usr/include
	crt_dir=$SDK/sysroot/usr/lib
	gcc_dir=$wrkdir/zig-crt
	msvc_lib_dir=
	kernel32_lib_dir=
	darwin_sdk_dir=
	EOF
	zig_flags="--prefix $PREFIX --system $wrkdir/zig-pkg --libc $wrkdir/zig-libc.txt \
		--search-prefix $LOCALBASE -Dtarget=$ARCH-linux-musl -Dcpu=baseline \
		-Doptimize=ReleaseFast -j$JOBS"
}

# A port whose build runs what it builds (vm=yes): Inix's programs run
# in a virtual machine of the port's own, booted from the runner's image
# when first wanted (vm-exec.sh, VM_RUNNER: make's), and stopped when we
# are done with the port.
vm_env() {
	[ "$vm" = yes ] && [ $MODE = cross ] || return 0
	# (9P, which shares the build with it, wants an IOMMU: amd64's.)
	[ $MACHINE = amd64 ] || die "$origin: its build runs Inix's programs, in the runner, which is amd64's"
	[ -f "${VM_RUNNER:-}/disk.img" ] || die "no runner image (make runner)"
	export VM_RUNNER VM_DIR="$wrkdir/vm"
	gi_wrappers
}

# GObject introspection's tools, the host's (make host-tools), for Inix:
# the scanner builds its dump program with the SDK's compiler (and our
# pkg-config) and runs it in the virtual machine, finds the libraries it
# was linked with by their ELF headers (as ldd would list them), and
# both look for the depends' .gir files in LOCALBASE.  (The typelibs
# g-ir-compiler writes are the same on every little-endian machine.)
# They come first in PATH, as GObject introspection's own build finds
# them there; Meson finds them in the cross file.
gi_wrappers() {
	gi=$wrkdir/gi-bin
	case :$PATH: in *:$gi:*) return 0 ;; esac
	scanner=$(command -v g-ir-scanner) && compiler=$(command -v g-ir-compiler) || return 0
	mkdir -p "$gi"
	cat > "$gi/inix-ldd" <<-EOF
	#!/bin/sh
	$READELF -d "\$1" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/	\1 => \1 (0x0)/p'
	EOF
	cat > "$gi/g-ir-scanner" <<-EOF
	#!/bin/sh
	export CC='$CC' PKG_CONFIG='$wrkdir/pkg-config'
	exec $scanner --use-binary-wrapper=$PORTSDIR/Mk/vm-exec.sh --use-ldd-wrapper=$gi/inix-ldd \\
	    --add-include-path=$LOCALBASE/share/gir-1.0 "\$@"
	EOF
	cat > "$gi/g-ir-compiler" <<-EOF
	#!/bin/sh
	exec $compiler --includedir=$LOCALBASE/share/gir-1.0 "\$@"
	EOF
	chmod +x "$gi/inix-ldd" "$gi/g-ir-scanner" "$gi/g-ir-compiler"
	export PATH="$gi:$PATH"
}

vm_stop() {
	if [ "${vm:-}" = yes ] && [ -f "${VM_DIR:-}/qemu.pid" ]; then
		sh "$PORTSDIR/Mk/vm-exec.sh" -s
	fi
}
trap vm_stop EXIT

rust_env() {
	command -v cargo > /dev/null || die "$origin: no Rust (make host-tools)"
	pkg_config_wrapper
	rt=$ARCH-unknown-linux-musl
	RT=$(echo "$rt" | tr 'a-z-' 'A-Z_')
	ut=$(echo "$rt" | tr '-' '_')
	sysroot=$(rustc --print sysroot)
	[ -f "$sysroot/lib/rustlib/$rt/lib/inix/libunwind.a" ] ||
		die "$origin: Rust has no standard library for $rt (make host-tools)"
	export CARGO_HOME="$DISTDIR/cargo" CARGO_BUILD_TARGET=$rt CARGO_BUILD_JOBS=$JOBS
	export CARGO_TARGET_DIR="$builddir" CARGO_PROFILE_RELEASE_DEBUG=0
	export "CARGO_TARGET_${RT}_LINKER=$CC"
	# (RUSTFLAGS: over a project's own for the target, a static build for
	# musl, say; with a target named, not for its build scripts.)
	unwind=$sysroot/lib/rustlib/$rt/lib/inix
	export "RUSTFLAGS=-C target-feature=-crt-static -C link-self-contained=no -L native=$unwind"
	# (And for C linking Rust's libraries: the unwinder they name.)
	export LDFLAGS="${LDFLAGS:+$LDFLAGS }-L$unwind"
	# (Without the cc crate's own flags: its --target would be Linux's,
	# not the SDK's compiler's own, with Inix's sysroot.)
	export "CC_$ut=$CC" "CXX_$ut=$CXX" "AR_$ut=$AR" CRATE_CC_NO_DEFAULTS=1
	export "CFLAGS_$ut=$CFLAGS -fPIC" "CXXFLAGS_$ut=$CXXFLAGS -fPIC"
	export "PKG_CONFIG_$ut=$wrkdir/pkg-config" PKG_CONFIG_ALLOW_CROSS=1
}

# A Meson cross file: the SDK's tools, the machine they build for, and
# the recipe's answers for what Meson cannot run to find out
# (meson_properties: key=value ..., values as Meson's: true, 'text').
# Inix's programs never run on the host, though it is Linux on the same
# CPU, as Meson would otherwise think (needs_exe_wrapper); with vm=yes,
# they run in the runner's virtual machine (vm_env).
meson_cross() {
	pkg_config_wrapper
	wrapper=
	if [ "$vm" = yes ]; then
		wrapper="exe_wrapper = ['sh', '$PORTSDIR/Mk/vm-exec.sh']"
		[ -x "$wrkdir/gi-bin/g-ir-scanner" ] && wrapper="$wrapper
g-ir-scanner = '$wrkdir/gi-bin/g-ir-scanner'
g-ir-compiler = '$wrkdir/gi-bin/g-ir-compiler'"
		# (A Python module's, python=yes: the Python that Meson's
		# python module learns of (find_installation), the target's,
		# lang/python's; the host's still runs its build's scripts.  One
		# program, not a command: Meson keeps only a list's first word.)
		[ "$python" = yes ] && wrapper="$wrapper
python = '$PORTSDIR/Mk/vm-python.sh'"
	fi
	cat > "$wrkdir/cross.ini" <<-EOF
	[binaries]
	$wrapper
	c = '$CC'
	cpp = '$CXX'
	ar = '$AR'
	nm = '$NM'
	strip = '$STRIP'
	objcopy = '$OBJCOPY'
	pkg-config = '$wrkdir/pkg-config'

	[host_machine]
	system = 'linux'
	cpu_family = '$ARCH'
	cpu = '$ARCH'
	endian = 'little'

	[properties]
	needs_exe_wrapper = true
	EOF
	for p in $meson_properties; do
		echo "${p%%=*} = ${p#*=}"
	done >> "$wrkdir/cross.ini"
}

default_configure() {
	case $style in
	configure)
		# (Natively too: config.guess does not know Inix.)  With the
		# SDK, our pkg-config, for the SDK's .pc files, not the host's.
		# A libtool library shared, if the recipe says so.
		pc= shared=
		if [ $MODE = cross ]; then
			pkg_config_wrapper
			pc=PKG_CONFIG=$wrkdir/pkg-config
		fi
		[ "$libraries" = shared ] && shared="--enable-shared --disable-static"
		(cd "$wrksrc" && env CONFIG_SITE="$PORTSDIR/Mk/config.site" $pc $configure_env \
			./configure --build=$BUILD_TRIPLE --host=$TRIPLE --prefix=$PREFIX \
			$shared $configure_args) ;;
	cmake)
		tc=
		if [ $MODE = cross ]; then
			cmake_toolchain
			tc=-DCMAKE_TOOLCHAIN_FILE=$wrkdir/toolchain.cmake
		fi
		cmake -S "$wrksrc" -B "$builddir" -G Ninja $tc -DCMAKE_BUILD_TYPE=Release \
			-DCMAKE_INSTALL_PREFIX=$PREFIX $cmake_args ;;
	meson)
		# (Static libraries, as the ports' are, unless the
		# recipe says libraries=shared: programs link libc.so alone.)
		[ $MODE = cross ] || die "$origin: Meson ports are built with the SDK"
		meson_cross
		# (A Python module's bytecode is not made as it installs: that
		# is the target's Python's to do, and the machine is gone by
		# then.  It is made as the module is first imported.)
		py=
		[ "$python" = yes ] && py=-Dpython.bytecompile=-1
		env CFLAGS="$CFLAGS" CXXFLAGS="$CXXFLAGS" meson setup "$builddir" "$wrksrc" \
			--cross-file "$wrkdir/cross.ini" --prefix=$PREFIX --buildtype=release \
			--default-library=$libraries $py $meson_args ;;
	cargo)
		[ $MODE = cross ] || die "$origin: Rust ports are built with the SDK"
		(cd "$wrksrc" && cargo fetch --locked) ;;
	zig)
		# zig fetch leaves its unpacking behind in tmp (it cannot remove a
		# directory it has just filled, it says), where it is not wanted.
		for url in $zig_deps; do
			h=$(zig fetch "$DISTDIR/$(distfile_name "$url")" 2> /dev/null) ||
				die "$origin: zig fetch $(distfile_name "$url")"
			zig_unpack "$h"
		done
		rm -rf "$ZIG_GLOBAL_CACHE_DIR/tmp" ;;
	make|none) ;;
	*) die "$origin: no such style: $style" ;;
	esac
}

default_build() {
	case $style in
	configure|make) (cd "$wrksrc" && $MAKE -j"$JOBS" $make_args $make_target) ;;
	cmake) cmake --build "$builddir" -j "$JOBS" ${make_target:+--target $make_target} ;;
	meson) ninja -C "$builddir" -j "$JOBS" $make_target ;;
	cargo) (cd "$wrksrc" && cargo build --release --locked $cargo_args) ;;
	# Zig asks $CC where the host's C library is, for the programs the
	# build runs; what is built for Inix has its libc file.
	zig) (cd "$wrksrc" && CC=$HOST_CC CXX=$HOST_CXX DESTDIR=$wrkdir/zig-stage \
		zig build $zig_flags $zig_args) ;;
	none) ;;
	esac
}

default_install() {
	case $style in
	configure|make) (cd "$wrksrc" && $MAKE $make_args DESTDIR="$stagedir" PREFIX=$PREFIX \
				$install_target) ;;
	cmake) DESTDIR=$stagedir cmake --install "$builddir" ;;
	meson) DESTDIR=$stagedir meson install -C "$builddir" --no-rebuild ;;
	cargo)
		# (Cargo's record of what it installed is not the package's.)
		(cd "$wrksrc" && cargo install --path . --locked --no-track \
			--root "$stagedir$PREFIX" $cargo_args) ;;
	zig) cp -R "$wrkdir/zig-stage$PREFIX/." "$stagedir$PREFIX/" ;;
	none) ;;
	esac
}

phase_configure() {
	done_ configure && return
	phase_patch
	phase_depends
	msg "configuring $pkgname"
	uses_rust && rust_env
	uses_zig && zig_env
	vm_env
	if command -v pre_configure >/dev/null 2>&1; then (cd "$wrksrc" && pre_configure); fi
	if command -v do_configure >/dev/null 2>&1; then do_configure; else default_configure; fi
	if command -v post_configure >/dev/null 2>&1; then (cd "$wrksrc" && post_configure); fi
	mark configure
}

phase_build() {
	done_ build && return
	phase_configure
	msg "building $pkgname"
	uses_rust && rust_env
	uses_zig && zig_env
	vm_env
	if command -v do_build >/dev/null 2>&1; then (cd "$wrksrc" && do_build); else default_build; fi
	mark build
}

# Stripped programs; no libtool archives or info directory.
phase_stage() {
	done_ stage && return
	phase_build
	msg "staging $pkgname"
	uses_rust && rust_env
	uses_zig && zig_env
	vm_env
	rm -rf "$stagedir" && mkdir -p "$stagedir$PREFIX"
	if command -v do_install >/dev/null 2>&1; then (cd "$wrksrc" && do_install); else default_install; fi
	if command -v post_install >/dev/null 2>&1; then (cd "$wrksrc" && post_install); fi
	[ -d "$stagedir$PREFIX" ] || die "$origin: nothing installed under $PREFIX"
	find "$stagedir$PREFIX" -name '*.la' -type f -exec rm -f {} +
	rm -f "$stagedir$PREFIX/share/info/dir"
	# A link in bin or sbin to elsewhere in the prefix (../libexec/...)
	# is resolved from /bin or /sbin, where the unions show it: its
	# target is named from the prefix instead.
	for d in bin sbin; do
		[ -d "$stagedir$PREFIX/$d" ] || continue
		find "$stagedir$PREFIX/$d" -type l | while read -r l; do
			t=$(readlink "$l")
			case $t in
			../../*) ;;
			../*) ln -sf "$PREFIX/${t#../}" "$l" ;;
			esac
		done
	done
	for d in bin sbin libexec; do
		[ -d "$stagedir$PREFIX/$d" ] || continue
		find "$stagedir$PREFIX/$d" -type f | while read -r f; do
			if [ "$(dd if="$f" bs=1 skip=1 count=3 2>/dev/null)" = ELF ]; then
				$STRIP "$f"
			fi
		done
	done
	own_copies
	mark stage
}

# The base system's shared libraries (/lib: libudev, libseat) are one
# copy on the machine, which every program and library uses, and whose
# structures only it lays out.  A port with a copy of its own (from a
# static archive, or vendored: a bundled libudev) would hand them to
# another copy, or interpose its own on the rest: a stop, then.  (But
# devel/sysroot's are those very libraries, for building on Inix: they
# are linked with, but what runs is /lib's, where the dynamic linker
# looks.)
own_copies() {
	[ "$origin" = devel/sysroot ] && return 0
	command -v "$NM" > /dev/null 2>&1 || return 0
	find "$stagedir$PREFIX" -type f \( -name '*.so*' -o -path '*/bin/*' -o -path '*/sbin/*' \
	    -o -path '*/libexec/*' \) | while read -r f; do
		[ "$(dd if="$f" bs=1 skip=1 count=3 2>/dev/null)" = ELF ] || continue
		if $NM "$f" 2>/dev/null | grep -q ' [TtDd] \(udev_new\|libseat_open_seat\)$'; then
			die "$origin: ${f#"$stagedir"} has a libudev or libseat of its own" \
			    "(link the base system's: -ludev, -lseat)"
		fi
	done || exit 1
}

# Something in the port's directory newer than the file?
port_newer() {
	[ -n "$(find "$portdir" -newer "$1" -print | head -n 1)" ]
}

# Is the package newer than everything in the port's directory, and not
# made from a stage older than the port?
pkg_current() {
	[ -f "$pkgfile" ] && ! port_newer "$pkgfile" &&
		! { done_ stage && port_newer "$wrkdir/.stage_done"; }
}

phase_package() {
	if [ "$force" = no ] && pkg_current; then
		return
	fi
	[ "$force" = no ] || rm -f "$wrkdir/.build_done" "$wrkdir/.stage_done"
	# A recipe changed since it was configured is configured again (its
	# arguments may be what changed: Meson and CMake in a new build
	# directory, as they will not set one up twice), and built again.
	if done_ configure &&
	   [ -n "$(find "$portdir/recipe" -newer "$wrkdir/.configure_done")" ]; then
		rm -f "$wrkdir/.configure_done" "$wrkdir/.build_done" "$wrkdir/.stage_done"
		rm -rf "$builddir"
	fi
	# A port changed since it was staged is staged again (its install
	# may be what changed); one whose build changed wants -f.
	if done_ stage && port_newer "$wrkdir/.stage_done"; then
		rm -f "$wrkdir/.stage_done"
	fi
	phase_stage
	msg "packaging $pkgname"
	root=$stagedir$PREFIX
	meta=$wrkdir/meta
	rm -rf "$meta" && mkdir -p "$meta"
	{
		echo "name $name"
		echo "version $version"
		echo "revision $revision"
		echo "origin $origin"
		echo "arch $ARCH"
		echo "comment $comment"
		echo "license $license"
		for d in $run_depends; do echo "depends $d"; done
	} > "$meta/+MANIFEST"
	# Each file and link, with its digest or target.
	(cd "$root" && find . ! -type d | sed 's|^\./||' | LC_ALL=C sort) | while read -r f; do
		if [ -L "$root/$f" ]; then
			echo "link $(readlink "$root/$f") $f"
		else
			echo "file $(sha256 "$root/$f") $f"
		fi
	done > "$meta/+CONTENTS"
	mkdir -p "$PKGDIR"
	# (Root's, whoever built it: the owners are what tar x as root sets.)
	tarflags="--owner=0 --group=0 --numeric-owner"
	tar --version 2>/dev/null | grep -q GNU && tarflags="--format=pax $tarflags"
	# (The metadata first, beside what goes under /local: tars, Inix's
	# among them, may take one -C.)
	cp "$meta/+MANIFEST" "$meta/+CONTENTS" "$root/"
	(cd "$root" && tar -cf - $tarflags +MANIFEST +CONTENTS $(ls | grep -v '^+')) |
		gzip -9 > "$pkgfile.part"
	rm -f "$root/+MANIFEST" "$root/+CONTENTS"
	mv "$pkgfile.part" "$pkgfile"
	msg "$pkgfile"
}

phase_installed() {
	m=$DESTBASE/var/db/pkg/$name/+MANIFEST
	[ -f "$m" ] && grep -q "^version $version\$" "$m" &&
		grep -q "^revision $revision\$" "$m" &&
		[ -z "$(find "$pkgfile" -newer "$m" 2>/dev/null)" ]
}

# Run a command where it may write $DESTBASE: as ourselves if we may (as
# root does, and a user into an SDK), else as root, with $SU_CMD.
as_dest() {
	d=$DESTBASE
	while [ ! -e "$d" ]; do d=$(dirname "$d"); done
	if [ -w "$d" ]; then
		"$@"
	else
		# (sudo passes on little of the environment: what we need, then.)
		$SU_CMD env DESTBASE="$DESTBASE" ${SDK:+SDK="$SDK"} "$@"
	fi
}

# Remove the installed package of the name (any version): its files and
# links, then the directories they leave empty.
# GLib's settings schemas, compiled together for the programs to read
# (share/glib-2.0/schemas/gschemas.compiled), when a package with any
# comes or goes: by the glib-compile-schemas on the PATH (devel/glib's
# on Inix; the host's, of make host-tools, for an image), if there is
# one.  (The file is no package's.)
schemas_changed() {
	grep -q ' share/glib-2.0/schemas/' "$1" || return 0
	s=$DESTBASE/share/glib-2.0/schemas
	if ! ls "$s"/*.gschema.xml > /dev/null 2>&1; then
		rm -f "$s/gschemas.compiled"
		rmdir "$s" 2>/dev/null || true
	elif command -v glib-compile-schemas > /dev/null; then
		glib-compile-schemas "$s" || msg "warning: $s: not compiled"
	fi
}

pkg_delete() {
	db=$DESTBASE/var/db/pkg/$1
	[ -f "$db/+CONTENTS" ] || return 0
	msg "removing $(sed -n 's/^version //p' "$db/+MANIFEST") of $1 from $DESTBASE"
	sed 's/^[a-z]* [^ ]* //' "$db/+CONTENTS" | while read -r f; do
		rm -f "$DESTBASE/$f"
		d=$(dirname "$f")
		while [ "$d" != . ] && rmdir "$DESTBASE/$d" 2>/dev/null; do
			d=$(dirname "$d")
		done
	done
	schemas_changed "$db/+CONTENTS"
	rm -rf "$db"
}

# Install a package file, in place of the one of its name before, and
# register it in $DESTBASE/var/db/pkg/<name>.
# (Packages may be added side by side, as make adds a port's depends:
# each one's +MANIFEST and +CONTENTS go by way of a directory of its own,
# and only its files, by their top directories, into $DESTBASE.)
pkg_add() {
	tmp=$(mktemp -d "${TMPDIR:-/tmp}/port.XXXXXX")
	gzip -dc "$1" | (cd "$tmp" && tar xf - +MANIFEST +CONTENTS)
	n=$(sed -n 's/^name //p' "$tmp/+MANIFEST")
	[ -n "$n" ] || { rm -rf "$tmp"; die "$1: not a package"; }
	pkg_delete "$n"
	msg "installing $(basename "$1" .tgz) into $DESTBASE"
	db=$DESTBASE/var/db/pkg/$n
	mkdir -p "$DESTBASE" "$db"
	top=$(gzip -dc "$1" | tar tf - | sed 's|/.*||' | grep -v '^+' | sort -u)
	if [ -n "$top" ]; then
		gzip -dc "$1" | (cd "$DESTBASE" && tar xf - $top)
	fi
	mv "$tmp/+MANIFEST" "$tmp/+CONTENTS" "$db/"
	rm -rf "$tmp"
	touch "$db/+MANIFEST"           # (when: a package made again since is not installed)
	schemas_changed "$db/+CONTENTS"
}

phase_deinstall() {
	[ -f "$DESTBASE/var/db/pkg/$name/+CONTENTS" ] || return 0
	as_dest sh "$SELF" delete "$name"
}

phase_install() {
	phase_package
	phase_installed && [ "$force" = no ] && return
	for dep in $run_depends; do
		sh "$SELF" installed "$dep" || sh "$SELF" install "$dep"
	done
	as_dest sh "$SELF" add "$pkgfile"
}

# ---------------------------------------------------------- main

SELF=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
force=no
while getopts f c; do
	case $c in
	f) force=yes ;;
	*) die "usage: port.sh [-f] target origin..." ;;
	esac
done
shift $((OPTIND - 1))
[ $# -ge 2 ] || die "usage: port.sh [-f] target origin..."
goal=$1
shift
DESTBASE=${DESTBASE:-$LOCALBASE}
export PORTSDIR DISTDIR WRKDIRPREFIX PKGDIR SDK LOCALBASE DESTBASE JOBS SU_CMD

case $goal in
add)    for f in "$@"; do pkg_add "$f"; done; exit ;;
delete) for n in "$@"; do pkg_delete "$n"; done; exit ;;
esac

for o in "$@"; do
	load "$o"
	case $goal in
	extract|patch|configure|build|stage|package|install)
		if patches_newer; then
			msg "$origin's patches changed: starting again"
			rm -rf "$wrkdir"
		fi ;;
	esac
	case $goal in
	fetch)     phase_fetch ;;
	checksum)  phase_checksum ;;
	makesum)   phase_makesum ;;
	extract)   phase_extract ;;
	patch)     phase_patch ;;
	configure) phase_configure ;;
	build)     phase_build ;;
	stage)     phase_stage ;;
	package)   phase_package ;;
	install)   phase_install ;;
	installed) phase_installed ;;
	deinstall) phase_deinstall ;;
	clean)     rm -rf "$wrkdir" ;;
	pkgname)   echo "$pkgname" ;;
	*) die "no such target: $goal" ;;
	esac
	vm_stop
done
