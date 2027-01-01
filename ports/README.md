# Ports

This is the reference for writing ports.  For installing and building
them, see the handbook's
[Chapter 9, Installing Software: Ports](../share/doc/ports.md).

Other people's programs, built for Inix.  A port is a directory,
`category/name`, holding:

- `recipe`: a shell fragment saying what the program is and how to build
  it;
- `distinfo`: the SHA-256 and size of each file it downloads;
- `patches/*.patch`: changes to the program for Inix, applied in order
  with `patch -p1`.

`Mk/port.sh` builds a port into a package, a `.tgz`, and installs
packages.  Everything is installed under `/local`, with `/local/bin`
also in `/bin` (a union `/etc/rc` makes).

## On the host

Ports are built on the host with the SDK, `make sdk`: clang and lld
from the host, and Inix's headers, C library and compiler runtime.  The
SDK's compiler is `$(O)/sdk/bin/<arch>-inix-linux-musl-clang`.  Clang
sees Inix as Linux with musl: programs are linked against libc.so (the
ports' own libraries are mostly static), and configure scripts work with
`--host`.

    make port P=lang/lua        lang/lua's package, in $(O)/packages
    make host-tools             CMake, Meson and Ninja, Python's Mako,
                                PyYAML and packaging, GLib's tools,
                                gperf, cvt, cbindgen and sassc (for
                                ports that use them; made when such a
                                port is built, if not there)

The host's GLib tools (`glib-compile-resources`, `glib-compile-schemas`,
`glib-mkenums`, ...) are built from `devel/glib`'s distfile, as the ports
above GLib run them while they build; Meson finds that GLib for the
build machine (`PKG_CONFIG_PATH_FOR_BUILD`), and the SDK's for Inix.
The host's `msgfmt` translates the XML that the depends have rules for
(polkit's actions, GSettings' schemas): `port.sh` points it at the
SDK's (`GETTEXTDATADIRS`).

The disk image installs the ports that `CONFIG_IMAGE_PORTS` names
(`category/name`, separated by spaces) into `/local`.  Their tests
are in `tools/test/ports.cases`; for a configuration with every port
there:

    make test CASES=tools/test/ports.cases

`port.sh` can also be run alone, given the SDK:

    SDK=obj/sdk sh ports/Mk/port.sh package lang/lua

Its targets are `fetch`, `checksum`, `extract`, `patch`, `configure`,
`build`, `stage`, `package`, `install` and `deinstall` (each doing
those before it as needed), and `clean`, `makesum` (writing
`distinfo`), `installed` and `pkgname`; `add` and `delete` take
package files and names, not ports.  `-f` builds the package again even
when it is newer than its port.  A port whose `patches/` or `files/`
changed since they were applied starts again from its distfiles.  After
other changes to its recipe, its package is only staged again: `-f`
builds it again, and `clean` first configures it again too.

## On Inix

Ports build on Inix itself, with `devel/llvm` (clang, lld and the binary
tools, with Inix's C library and libc++), `devel/bmake` and
`lang/onetrue-awk` (awk, for configure scripts) in `/local`.
For that, set `CONFIG_IMAGE_PORTS_BUILD` (`make menuconfig`, Disk
image), which puts them on the disk image and makes the root partition
big enough, and make the image.  Then, on Inix:

    port lang/lua               fetch, build, package and install it
    port list                   the ports, and which are installed
    port sync                   bring /src/ports up to date
    port outdated               what installed is older than its port
    port upgrade                build and install those

`port` (port(1)) is `Mk/port.sh` with bmake, run on the source tree's
copy of the ports, `/src/ports` (or `$PORTSDIR`); it takes the same
targets (`port build lang/lua`).

Anyone may build.  Root keeps the distfiles, work and packages in the
tree; a user who may not write it keeps them in `~/.ports`.  Packages
are root's whoever made them (`tar --owner=0 --group=0`).  Where
`DESTBASE` may not be written (`/local`, to a user), `install` and
`deinstall` run `port.sh add` (a package file) and `port.sh delete` (a
package's name) with `$SU_CMD`, `sudo` by default: those read no recipe,
so nothing a port runs does so as root.

Distfiles come from their sites, by HTTP or HTTPS (Inix's `fetch`,
checking certificates against `/etc/ssl/cert.pem`).  If set,
`MASTER_SITE_OVERRIDE` names a mirror of them, by file name, that
`port.sh` tries first: the tests use the host's `build/distfiles`, which
`tools/test/run.py` serves at `http://10.0.2.2:8800/`, so that they need
no Internet.  Building LLVM itself on Inix would want CMake and Ninja,
which are not ported yet.

## A recipe

    name=xz
    version=5.8.5
    comment="XZ Utils: LZMA2 compression (xz, unxz, xzcat) and liblzma"
    license=0BSD
    www=https://tukaani.org/xz/
    distfiles="https://github.com/tukaani-project/xz/releases/download/v$version/xz-$version.tar.gz"
    configure_args="--disable-shared --disable-nls"

Its variables:

| variable | meaning |
| --- | --- |
| `name`, `version` | the package is `name-version.tgz` |
| `revision` | bumped when the port changes but not the program, so that `port outdated` sees it |
| `comment`, `license`, `www` | for the package's `+MANIFEST` |
| `distfiles` | URLs, kept in `$DISTDIR` once fetched (named by the URL's last part, or by what follows a `#`); none for a port of Inix's own, whose source is its `files/` |
| `wrksrc` | the directory they unpack to, if not `name-version` |
| `style` | `configure` (the default), `cmake`, `meson`, `cargo` (Rust's), `make` or `none` |
| `configure_args`, `configure_env` | for `./configure` |
| `libraries` | `static` (the default) or `shared`: the port's libraries (Meson's `--default-library`; configure's `--enable-shared --disable-static`) |
| `cmake_args` | for `cmake` |
| `meson_args` | for `meson setup` (with the SDK only: Meson is not ported) |
| `meson_properties` | `key=value ...` for the cross file's `[properties]`: what a Meson build would run a test program to learn |
| `cargo_args` | for `cargo build` and `cargo install` (`--features ...`, `--bin ...`) |
| `rust` | `yes`: the port's build runs Cargo (as Meson may), and wants its settings |
| `vm` | `yes`: the port's build runs what it builds (Meson's checks, GObject introspection's scanner), in the runner's virtual machine |
| `make_args`, `make_target`, `install_target` | for `make` |
| `depends` | ports it is built with, installed first into the SDK (on one line: make reads it) |
| `run_depends` | ports it needs installed to run |

A recipe can define the functions `post_patch`, `pre_configure`,
`do_configure`, `post_configure`, `do_build`, `do_install` and
`post_install`; `do_` ones are used instead of the style's.  They run
in the source directory and install into `$stagedir$PREFIX`.  These are
set for them: `CC`, `CXX`, `AR`, `RANLIB` and the other tools, `CFLAGS`,
`MAKE`, `JOBS`, `PREFIX` (`/local`), `ARCH` (x86_64, aarch64: the
compiler's name), `MACHINE` (amd64, arm64: Inix's), and `HOST_CC` and
`HOST_CXX` (the build machine's compilers, for programs run while building).

Configure scripts are given `Mk/config.site`: what they cannot find out
when cross-compiling, and what they would get wrong.

## Packages

A package is a gzipped tar of what the port installs, relative to
`/local`, with two files first:

- `+MANIFEST`: `name`, `version`, `revision`, `origin`, `arch`,
  `comment`, `license`, and `depends` for each run dependency;
- `+CONTENTS`: a line for each file, `file <sha256> <path>`, or link,
  `link <target> <path>`.

Installed, these are kept in `/local/var/db/pkg/<name>/`.  Installing a
package removes the one of its name installed before.  Packages may be
installed side by side (make installs a port's depends so, in the SDK).
When one with GLib settings schemas comes or goes, the schemas are
compiled again (`share/glib-2.0/schemas/gschemas.compiled`, which
GSettings reads) by the `glib-compile-schemas` on the `PATH`: Inix's,
or for a disk image the host's.

## The tree and the system

The ports follow the source tree's branch: `port sync` on Inix takes
the branch's `ports/` (port(1)).  `Mk/base-version` is the oldest
release of Inix the tree's ports build and run on (`uname -r`, from
`sys/sys/version.h`); a port that needs something new in the base
raises it, and `port sync` refuses the tree on an older system.

## Things to know when porting

- `fork`, `vfork` and `exec` are as on Unix, but an epoll set is each
  process's own after a fork, rather than one instance shared.
- Programs are position independent and linked against libc.so, which
  is the dynamic linker too (`/lib/ld-musl-<arch>.so.1`); `-static`
  links one statically (`devel/llvm` is).  The ports' libraries are
  static (`--disable-shared` and the like) unless they must be one in a
  process however many others use them, so `devel/pkgconf`'s
  `pkg-config` gives the flags for linking statically (with a library's
  own libraries) without `--static`.  Shared are `devel/libcxx`'s
  `libc++.so.1`, `graphics/mesa`'s libraries (`libEGL`, `libGLESv2`
  and `libgbm`, and the `libgallium` they share), and those of
  `libraries=shared`: `graphics/wayland`'s (its interfaces are compared
  by address), GLib's and every library built on GObject (types are
  registered once in a process), and those whose objects the others
  hand each other (FreeType's faces, fontconfig's patterns, cairo's
  surfaces).  A static library linked into a shared one must be position
  independent (`--with-pic`, as `textproc/expat`'s is).  A port whose
  package has shared libraries of another's names that port in
  `run_depends`, so that installing it installs them.  `libgbm` opens
  its backend, `/local/lib/gbm/dri_gbm.so`, with `dlopen`.
- Meson cannot run a test program for Inix while it builds, as Inix's
  programs never run on the host (the cross file says so:
  `needs_exe_wrapper`); a build that would run one asks the cross file's
  properties instead (`meson_properties`, as `devel/glib`'s recipe).
- Rust is the host's (`make host-tools`: Rust's own release, of the
  version in `Mk/rust.sums`), building for Inix as for Linux with musl
  (`x86_64-unknown-linux-musl`), linked against libc.so by the SDK's
  compiler; `port.sh` gives Cargo its settings (`rust_env`).  Crates
  come from crates.io when the port is configured, by `Cargo.lock`
  (`--locked`), and are kept with the distfiles (`cargo/`).  Rust
  programs build with the SDK only: there is no Rust on Inix.
- Zig is the host's too (`make host-tools`: Zig's own release, of the
  version in `Mk/zig.sums`), patched for Inix (`Mk/zig-inix.patch`): a
  program linking musl makes Linux's system calls through the C
  library, which Inix's take, not by the `syscall` instruction; and
  `zig build --libc` (the SDK's sysroot) is for what is built for Inix,
  not for the programs a build makes for the host to run.  A recipe
  says `style=zig`; its `zig_deps` are the packages `build.zig.zon`
  names (an archive of a git commit is that commit's package: Zig knows
  a package by what is in it), fetched and checked as distfiles, and
  unpacked for the build, which is offline (`--system`), each in a
  directory of its hash.  `zig_args` are the build's options.  Zig programs build with the SDK
  only: there is no Zig on Inix.
- A build that runs what it builds says `vm=yes`: Meson then has an exe
  wrapper (`Mk/vm-exec.sh`), which runs the program in a virtual
  machine of the port's own, the runner (`make runner`: the base
  system, with the build directory shared at the same path), booted
  when first wanted and stopped when `port.sh` is done.  Meson's checks
  then run there too, rather than being answered by `meson_properties`.
  The port's work directory has the job directories (`vm/jobs`) and
  the machine's console (`vm/console.log`).  The runner is amd64's for
  now: 9P wants an IOMMU, and Inix drives none of arm64's.
- GObject introspection: with `vm=yes`, `port.sh` gives Meson wrapped
  `g-ir-scanner` and `g-ir-compiler` (the host's, `make host-tools`):
  the scanner's dump program is built by the SDK's compiler and run in
  the machine, and the `.gir` files of the depends are found in the
  SDK.  A port with introspection data depends on
  `devel/gobject-introspection` and, for GLib's, `devel/glib-gir`.
- A Python module built by Meson (`devel/py-gobject`) says `vm=yes` and
  `python=yes`: Meson's python module then learns of the target's
  Python (`lang/python`, a depend), run in the machine
  (`Mk/vm-python.sh`), for its version, its modules' suffix and where
  they go.  Its bytecode is made as a module is first imported, not as
  the port installs.  The host's Python still runs the build's scripts.
- GLib's programs find their data in `/local/share` and then `/share`,
  and their configuration in `/local/etc/xdg` and then `/etc/xdg`, when
  `XDG_DATA_DIRS` and `XDG_CONFIG_DIRS` are not set
  (`devel/glib/patches/xdg-dirs.patch`).
- Graphics: `graphics/libdrm` finds the virtio GPU without Linux's
  `/sys` (`patches/inix-devices.patch`: the driver says where it is on
  PCI, `DRM_IOCTL_INIX_PCIINFO`), and `graphics/mesa` draws with the
  host's GPU (virgl) through EGL and GBM, as `graphics/kmscube` shows.
  It needs QEMU's `virtio-gpu-gl-pci` (`make run` and `make test` use it
  when the host has a render node, `/dev/dri/renderD128`).  An ioctl's
  arguments are at most 64 KiB on Inix, so virgl's command buffers are
  smaller than Linux's (`graphics/mesa/patches/virgl-cmdbuf-size.patch`).
- `epoll`, `eventfd`, `signalfd`, `timerfd` and `inotify` work (GIO's
  file monitors are inotify's), but each of the middle three is the
  process's own: a forked child has a copy of an eventfd's count, and a
  timerfd that fails.  `inotify` watches files on disk file systems,
  not `/dev` or `/proc` (libc.md, Section 19.7.2).
- The console's terminal type is `inix` (`devel/ncurses` has its
  terminfo entry): cursor movement, erasing, bold, reverse and eight
  colours, but no scrolling regions or insertion.
- File mappings are private copies: a shared, writable mapping of a file
  fails (`ENODEV`).
- Man pages are installed in `/local/share/man`, but Inix's `man` does
  not read troff.
- `/local/bin` is seen through `/bin` too, and `/local/sbin` through
  `/sbin`, where a link's relative target leaves `/local`
  (`../libexec/x` is `/libexec/x` there): `port.sh` makes such targets
  absolute (`/local/libexec/x`) when it stages a port.
- Take a release's tarball where there is one.  GitHub and GitLab make a
  commit's archive when it is asked for, and have changed how (its top
  directory, its compression): its checksum changes with the same files
  in it.  When one no longer matches, compare what is in the old and new
  ones before taking the new one's checksum (`port.sh makesum`).
