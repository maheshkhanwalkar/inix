# Chapter 9. Installing Software: Ports

## 9.1. Synopsis

The base system is small: a shell, the standard commands and the
servers.  Other software, a compiler, git, curl, editors and
libraries, comes from the *ports tree*, a set of recipes for building
other people's programs for Inix, after the BSDs' ports.

After reading this chapter, you will know:

- what a port and a package are, and where packages are installed;
- which ports exist;
- how to put ports on the disk image, built on the host;
- how to build and install ports on Inix itself, as root or as a user;
- how to bring the ports tree up to date and upgrade what is installed;
- what to watch for when porting a program, and where the reference
  for writing ports is.

## 9.2. Ports and packages

A *port* is a directory in `ports/`, named by its *origin*,
`category/name`, which holds:

- `recipe`: a shell fragment saying what the program is, where to
  download it, and how to build it;
- `distinfo`: the SHA-256 checksum and size of each file it downloads
  (its *distfiles*);
- `patches/`: changes to the program for Inix.

Building a port produces a *package*, a gzipped tar of the files it
installs with a manifest, `name-version.tgz`.  Packages are installed
under `/local`, and their commands appear in `/bin` through a union
`/etc/rc` makes (Chapter 8).  So the base system stays apart, and
removing `/local` removes every package.

Software built by ports may be under any licence, including the GPL;
it never becomes part of the base tree.

## 9.3. The ports available

| Origin | What it is |
|---|---|
| `accessibility/at-spi2-core` | accessibility over D-Bus (AT-SPI), and ATK, for GTK |
| `archivers/bzip2` | bzip2, bunzip2, bzcat and libbz2 |
| `archivers/xz` | XZ Utils: xz, unxz, xzcat and liblzma |
| `archivers/zlib` | the zlib compression library |
| `archivers/zstd` | Zstandard: zstd and libzstd |
| `audio/alsa-lib` | ALSA's library, `libasound`: the sound card (`/dev/snd`); its "default" device is PipeWire's when that is installed, else the card through the plug plugin |
| `audio/alsa-utils` | `aplay`, `arecord`, `amixer`, `alsamixer`, `speaker-test` |
| `audio/libcanberra` | event sounds, played through PipeWire's PulseAudio server (or not at all, with none running), for Muffin and Cinnamon (with GTK 3's) |
| `audio/libogg` | the Ogg container, for libvorbis |
| `audio/libpulse` | PulseAudio's client library and `pactl`, `pacat`, `paplay`, for PipeWire's `pipewire-pulse` |
| `audio/libsndfile` | reading and writing sound files (WAV, AIFF, ...), for libpulse |
| `audio/libvorbis` | the Vorbis audio codec, for libcanberra |
| `audio/pipewire` | the sound server: `pipewire`, `pipewire-pulse` (PulseAudio's clients), `pw-cli`, `pw-top`; ALSA's "default" device through it |
| `audio/wireplumber` | PipeWire's session manager: finds the cards (libudev) and makes their sinks; `wpctl` |
| `databases/sqlite` | SQLite and its shell |
| `devel/bmake` | NetBSD's make |
| `devel/dbus` | D-Bus: `dbus-daemon`, the desktop's message bus, and libdbus |
| `devel/fossil` | Fossil version control |
| `devel/fribidi` | the Unicode bidirectional algorithm, for Pango |
| `devel/git` | Git |
| `devel/glib` | GLib, GObject and GIO, the GNOME platform's base, with `gio`, `gdbus` and `gsettings` |
| `devel/glib-gir` | GLib's, GObject's and GIO's introspection data |
| `devel/gobject-introspection` | GObject introspection: the libraries' types for other languages (typelibs, libgirepository) |
| `devel/gperf` | GNU gperf, the perfect hash function generator |
| `devel/gsettings-desktop-schemas` | the desktop's shared settings (GSettings schemas) |
| `devel/json-c` | JSON in C, for AccountsService |
| `devel/json-glib` | JSON with GLib's types, for Clutter (Muffin) |
| `devel/libcxx` | LLVM's C++ library (libc++, libc++abi, libunwind) |
| `devel/libedit` | line editing and history (editline) |
| `devel/libevdev` | a library for input devices' events (evdev), for libinput |
| `devel/libevent` | event notification (epoll, timers, signals) |
| `devel/libffi` | calls to functions known only when running, for Wayland |
| `devel/libgsf` | structured files (OLE2, ZIP), for Nemo's search helpers |
| `devel/libgudev` | GObject's view of the devices (libudev), for Muffin |
| `devel/libltdl` | libtool's module loading, for libcanberra |
| `devel/libnotify` | desktop notifications over D-Bus, and `notify-send` |
| `devel/llvm` | clang and lld, the C and C++ compiler and linker, for Inix |
| `devel/mtdev` | multi-touch events made one kind, for libinput |
| `devel/ncurses` | curses, terminfo, and the terminal database |
| `devel/pcre2` | Perl-compatible regular expressions |
| `devel/pkgconf` | pkg-config |
| `devel/py-gobject` | PyGObject: GObject's libraries (GTK, GLib, Gio) for Python, through their introspection data |
| `devel/sysroot` | Inix's C library and headers, for building on Inix |
| `devel/tllist` | a typed linked list in one C header, for fcft and foot |
| `ftp/curl` | curl and libcurl, with HTTPS |
| `graphics/cairo` | 2D drawing to images, PNG files and X11 windows, with text (FreeType and fontconfig) |
| `graphics/gdk-pixbuf` | image loading for GTK (PNG, GIF, BMP, ICO, ...; SVG with `graphics/librsvg`) |
| `graphics/graphene` | vectors and matrices, for Clutter (Muffin) |
| `graphics/i915-firmware` | the display controller's firmware (DMC) for Intel's Kaby Lake, for i915 |
| `graphics/jpeg-turbo` | JPEG images (libjpeg-turbo), for GTK 4 |
| `graphics/kmscube` | a spinning cube: OpenGL ES, EGL and GBM on DRM (`kmscube -D /dev/dri/card0`) |
| `graphics/libdisplay-info` | reads what a display says it is (EDID) |
| `graphics/libdrm` | libdrm, with modetest and the other DRM test programs |
| `graphics/libepoxy` | OpenGL's, EGL's and GLX's functions, for GTK |
| `graphics/librsvg` | SVG pictures drawn with cairo, for GTK's icons, and `rsvg-convert` (Rust) |
| `graphics/mesa` | Mesa: OpenGL, OpenGL ES 1, 2 and 3, EGL on GBM, Wayland and X, and GLX, drawn by the host's GPU (virgl) or Intel's (iris) |
| `graphics/pixman` | pixel manipulation, for cairo and Weston |
| `graphics/png` | libpng |
| `graphics/py-cairo` | pycairo: cairo for Python |
| `graphics/tiff` | TIFF images (libtiff), for GTK 4 |
| `graphics/wayland` | Wayland's libraries and wayland-scanner |
| `graphics/wayland-protocols` | Wayland's protocols beyond the core one |
| `lang/cjs` | cjs, Cinnamon's GJS: JavaScript for GObject libraries, on SpiderMonkey |
| `lang/lua` | Lua (and `liblua`, for WirePlumber) |
| `lang/onetrue-awk` | the One True AWK |
| `lang/python` | Python 3, its standard library's modules built in (ssl on LibreSSL, sqlite3, ctypes, readline on libedit), and pip (`python3 -m ensurepip`, or a venv) |
| `lang/spidermonkey` | SpiderMonkey, Firefox's JavaScript engine, as a library (`libmozjs-140`, for cjs), and its shell, `js140` |
| `net/iwm-firmware` | firmware for Intel's Wireless 3165 |
| `net/wpa_supplicant` | wpa_supplicant, wpa_cli and wpa_passphrase |
| `print/freetype` | FreeType: fonts' glyphs |
| `print/harfbuzz` | HarfBuzz: text shaping |
| `security/gcr3` | certificates, keys and system prompts (gcr-base 3), for Cinnamon's keyring prompt |
| `security/libgcrypt` | GnuPG's cryptography, for gcr |
| `security/libgpg-error` | GnuPG's error codes and run-time library, for libgcrypt |
| `security/openpam` | PAM (OpenPAM), for programs that authenticate through it, with their policies in `/local/etc/pam.d`; `pam_permit` and `pam_deny` |
| `security/pam_inix` | PAM's module for Inix's passwords, which authd checks and changes (Inix's own) |
| `security/openssh` | ssh, scp, sftp, ssh-keygen, ssh-agent, and sshd |
| `security/p11-kit` | PKCS#11 modules loaded as configured, for gcr |
| `security/polkit` | polkit's libraries (authorization, authentication agents), for Cinnamon's agent; not yet `polkitd` |
| `shells/bash` | GNU bash (no process substitution: no named pipes or /dev/fd) |
| `sysutils/accountsservice` | the users' accounts over D-Bus (`accounts-daemon`, libaccountsservice), for Cinnamon's user applet and screen lock |
| `sysutils/greetd` | greetd, the login manager, and `agreety`, its greeter for a terminal |
| `sysutils/less` | less |
| `sysutils/logind` | sessions and the seat as systemd's logind keeps them, `logind-run`, libseat's backend for a compositor run as a user, PAM's `pam_logind`, and sd-login as libsystemd (Inix's own) |
| `sysutils/tmux` | tmux, the terminal multiplexer |
| `sysutils/upower` | power sources over D-Bus (`upowerd`, libupower-glib), with its dummy backend for now |
| `textproc/expat` | the Expat XML parser (a library) |
| `textproc/ibus` | IBus, the input methods' daemon and library, for Cinnamon's keyboard layouts |
| `textproc/iso-codes` | ISO's lists of countries, languages and currencies |
| `textproc/libxml2` | the XML library, and `xmllint` |
| `textproc/ripgrep` | ripgrep: `rg`, searching directories (Rust) |
| `textproc/sassc` | `sassc`, compiling Sass to CSS (for Cinnamon's themes, the host's own) |
| `x11-fm/nemo` | Nemo, Cinnamon's file manager, and its desktop's icons; folders shown change as their files do (inotify) |
| `x11-fonts/dejavu` | the DejaVu fonts |
| `x11-fonts/fcft` | fonts for programs that draw their own text: fontconfig, FreeType and HarfBuzz into pixman images, for foot |
| `x11-fonts/fontconfig` | Fontconfig: the fonts installed, and choosing among them (`fc-list`, `fc-match`) |
| `x11-fonts/libfontenc` | font encodings, for libXfont2 |
| `x11-fonts/libXfont2` | the X server's font library |
| `x11-servers/xwayland` | Xwayland: X11 programs on a Wayland compositor (drawn with OpenGL: glamor), with GLX |
| `x11-themes/adwaita-icon-theme` | GNOME's icons and cursors (Adwaita), which GTK falls back on |
| `x11-themes/gnome-backgrounds` | GNOME's wallpapers, Adwaita's (Cinnamon's background, and the login screen's) among them |
| `x11-themes/hicolor-icon-theme` | the icon theme every other falls back on |
| `x11-themes/xapp-symbolic-icons` | Linux Mint's symbolic icons (`xsi-*`), which Cinnamon's menu, applets and lock screen draw |
| `x11-toolkits/gtk3` | GTK 3 (Wayland and X11), with `gtk3-widget-factory` and `gtk3-demo` |
| `x11-toolkits/gtk-layer-shell` | GTK 3 windows as Wayland layer surfaces, for Nemo's desktop |
| `x11-toolkits/gtk4` | GTK 4 (Wayland and X11, drawn with OpenGL), with `gtk4-widget-factory` and `gtk4-demo` |
| `x11-toolkits/gtk4-layer-shell` | GTK 4 windows as Wayland layer surfaces, for Cinnamon's background daemon |
| `x11-toolkits/libadwaita` | libadwaita: GNOME's widgets and style for GTK 4, for Ghostty |
| `x11-toolkits/pango` | Pango: text layout, with `pango-view` |
| `x11-wm/muffin` | Muffin, Cinnamon's window manager and compositor (Wayland, with Xwayland) |
| `x11/cinnamon` | Cinnamon: the desktop's shell on Muffin, its panel, applets and menu (JavaScript, cjs) |
| `x11/cinnamon-desktop` | Cinnamon's desktop library: its settings' schemas, monitors, backgrounds, thumbnails |
| `x11/cinnamon-menus` | the applications menu from the installed .desktop files, for Cinnamon's menu |
| `x11/cinnamon-session` | Cinnamon's session manager: starts the desktop and its daemons, and logs out |
| `x11/cinnamon-settings-daemon` | Cinnamon's settings daemons (`csd-*`): power, keyboard, media keys, XSettings, ... |
| `x11/foot` | foot, a Wayland terminal emulator: the desktop's terminal (Ctrl-Alt-T in Cinnamon), with its terminfo entry |
| `x11/ghostty` | Ghostty, a terminal drawn with OpenGL, in GTK 4 and libadwaita windows (tabs, splits); Zig's |
| `x11/gtkgreet` | greetd's greeter in GTK, and the login screen: greetd's configuration, with gtkgreet in Weston's kiosk |
| `x11/libgnomekbd` | GNOME's keyboard layout library, for xapp |
| `x11/libICE` | the Inter-Client Exchange protocol, for session management |
| `x11/libinput` | input devices for Wayland compositors, and the `libinput` command |
| `x11/libSM` | X session management |
| `x11/libX11` | Xlib |
| `x11/libXau` | X authorization (`.Xauthority`) |
| `x11/libxcb` | XCB, the X protocol's C binding, with its extensions |
| `x11/libXcomposite` | the Composite extension |
| `x11/libXcursor` | X cursors from themes and files |
| `x11/libxcvt` | VESA CVT modes, for Xwayland's RandR |
| `x11/libXdamage` | the DAMAGE extension |
| `x11/libXext` | Xlib's common extensions (MIT-SHM, SHAPE, ...) |
| `x11/libXfixes` | the XFIXES extension |
| `x11/libXi` | the X Input extension |
| `x11/libXinerama` | the Xinerama extension |
| `x11/libxkbcommon` | keymaps as X11 and Wayland have them |
| `x11/libxkbfile` | XKB keymap files, for xkbcomp and the X server |
| `x11/libxklavier` | X keyboard layouts (XKB), for libgnomekbd |
| `x11/libXrandr` | the RandR extension: screens and their modes |
| `x11/libXrender` | the RENDER extension |
| `x11/libxshmfence` | shared-memory fences, for DRI3 and Present |
| `x11/libXtst` | the XTEST and RECORD extensions |
| `x11/libXxf86vm` | the XFree86-VidModeExtension, for Mesa's GLX |
| `x11/weston` | Weston, a Wayland compositor, with its kiosk and desktop shells and simple clients |
| `x11/xapp` | Linux Mint's cross-desktop library, for Cinnamon and its programs |
| `x11/xcb-proto` | XCB's protocol descriptions, for libxcb (Python, at build time) |
| `x11/xdotool` | X input and windows driven from programs: libxdo and `xdotool` |
| `x11/xdpyinfo` | `xdpyinfo`: what an X server says of itself |
| `x11/xkbcomp` | the XKB keymap compiler the X server runs |
| `x11/xkeyboard-config` | the keymaps libxkbcommon reads |
| `x11/xorgproto` | X11's protocol headers |
| `x11/xtrans` | the X transport code the X libraries and server compile in |

On a running system, `port list` shows them, with a star by those
installed, and `port installed` the installed packages and versions.

**sshd** (`ssh-keygen -A` makes the host keys; to run it at boot, kept
running, add `sshd  needs=/local/sbin/sshd  /local/sbin/sshd -D` to
`/etc/svc.conf` and `svc reload`: Section 5.3.1) logs users in as
login does: the user's ids, a
namespace of their own, the terminal at `/dev/tty` and their own
`/tmp` (Chapter 14).  It differs from Unix's in a few ways
(`patches/inix.patch`):

- passwords are checked against Inix's own hashes (`pw_check`);
- the privilege-separated child is `nobody`, in an empty namespace
  rather than a chroot of `/var/empty`;
- a process has one user id, so sshd cannot take the user's for a
  while and give it back: it reads `authorized_keys` as root, as a
  non-root sshd reads them as itself.  `StrictModes` still checks who
  owns the file and its directories;
- ptys have no names, and no owner or mode to set;
- there is no `ChrootDirectory`.

**Weston** runs as root, from a console terminal, and takes a terminal
of its own (5 to 12: the first free one) as a session of the seat
(Section 18.3); Ctrl-Alt-F1 goes back to the console, and Ctrl-Alt-F5
to Weston again.  It needs a directory for its socket:

    # mkdir -p -m 700 /tmp/xdg; export XDG_RUNTIME_DIR=/tmp/xdg
    # weston --shell=kiosk &
    # WAYLAND_DISPLAY=wayland-1 weston-simple-egl &

It draws with OpenGL ES (Mesa) and sets modes with DRM's older requests,
the atomic ones being still to come.

GTK's programs run on it, with a session bus for what they say to each
other (`dbus-run-session`, `devel/dbus`); the desktop shell lets a
window be larger than the screen, as `gtk3-widget-factory`'s is:

    # weston --shell=desktop &
    # WAYLAND_DISPLAY=wayland-1 dbus-run-session gtk3-widget-factory

**Muffin**, Cinnamon's compositor, asks logind for its session and its
devices (`sysutils/logind`, logind(8)): the system bus first, then
logind, then Muffin in a session of its own, which takes a terminal as
Weston's does:

    # mkdir -p /var/run/dbus; dbus-daemon --system --fork
    # /local/sbin/logind &
    # logind-run dbus-run-session muffin --wayland --display-server &

Its clients find it as `wayland-0`, in the session's runtime directory
(`XDG_RUNTIME_DIR=/var/run/user/0`), and X programs as `DISPLAY=:0`, the
Xwayland it starts.  It draws with desktop OpenGL (Mesa); until
Cinnamon runs on it, windows are shown on black.

**The login screen** (`x11/gtkgreet`, with `sysutils/greetd`) starts
Cinnamon at boot, as the user who logs in.  Its services are in
/etc/svc.conf, commented out: uncommented, svcd(8) starts the system
bus, logind, UPower and greetd, whose greeter is gtkgreet in Weston's
kiosk, run as the `greeter` account.  The name and password typed there
are checked by authd (PAM's `pam_inix`), and the session chosen
(/local/etc/greetd/environments: Cinnamon's) runs as that user, in a
session of logind's (`pam_logind`).  When it ends, the greeter is back:

    # sed -i -E 's/^#(dbus|logind|upowerd|greetd) /\1 /' /etc/svc.conf
    # svc reload

Sound: with `audio/alsa-utils` alone, programs play to the card itself
(`aplay -D plughw:0`), one at a time.  PipeWire mixes them; it,
WirePlumber, and pipewire-pulse for PulseAudio's clients, run as the
user, on a session bus:

    $ export XDG_RUNTIME_DIR=/tmp/xdg; mkdir -p -m 700 $XDG_RUNTIME_DIR
    $ eval $(dbus-launch --sh-syntax)
    $ pipewire & wireplumber & pipewire-pulse &
    $ wpctl status                   # the card's sink, the streams
    $ aplay sound.wav                # ALSA's "default" is PipeWire now

PipeWire runs without real-time priority (Inix has none) and without
inotify: a card is found when WirePlumber starts, not when plugged in.

## 9.4. Ports on the disk image

The simplest way to get software is to have the image carry it.
Ports are built on the host with the *SDK*: the host's clang and lld,
with Inix's headers, C library and compiler runtime.  In `make
menuconfig`, under "Disk image":

- **ports to install in /local** lists origins, separated by spaces:
  `lang/lua devel/git sysutils/less`;
- **build ports on Inix** adds clang, lld, bmake and awk, so that ports
  can be built on the machine itself (Section 9.5), and makes the root
  partition at least 1 GiB.

`make` then builds each port and its dependencies into a package and
installs them in the root partition's `/local`.  Distfiles are
downloaded once, into `build/distfiles`, and shared by every
configuration.

One port can be built on its own:

    host$ make port P=lang/lua       # the package, in build/packages

Ports that build with CMake or Meson need them and Ninja on the host;
`make host-tools` installs them in a Python virtual environment under the
build directory, and building such a port does so if needed.

> **Note:** some ports take long to build.  `devel/llvm` builds all
> of clang and lld, and takes tens of minutes even on a fast machine.
> Its package is about 100 MB.

## 9.5. Building ports on Inix

With "build ports on Inix" set, Inix can build ports itself, with the
`port` command:

    # port lang/lua               # fetch, build, package and install
    # port build lang/lua         # only so far
    # port -f lang/lua            # build again, even if up to date

`port` downloads distfiles from their sites, by HTTP or HTTPS
(checking certificates against `/etc/ssl/cert.pem`), checks them
against `distinfo`, applies the patches, configures, builds, packages,
and installs.  Ports a port needs are built and installed first.  The
ports tree is the source tree's copy, `/src/ports`, or the
directory `$PORTSDIR` names.

`port`'s targets go only so far: `fetch`, `checksum`, `extract`,
`patch`, `configure`, `build`, `stage`, `package`, or `install` (the
default); `deinstall` removes an installed package and `clean` the
work directory.

### 9.5.1. Building as a user

Anyone may build ports.  Root keeps the distfiles, work directories
and packages in the ports tree; a user who may not write the tree keeps
them in `~/.ports`.  To install, a user's `port` runs only the step
that puts the package in `/local` with `sudo`, which asks for their
password.  That step reads no recipe, so nothing a port's build runs
ever runs as root.  The files in a package belong to root, whoever
built it.

### 9.5.2. How long it takes

Building is CPU-bound in clang, as on any system, but two things are
specific to Inix:

- a configure script runs the compiler hundreds of times, and each run
  of clang starts a 100 MB program.  The file data cache keeps it in
  memory after the first run (Chapter 15), but each start still copies
  it into the new process.
- the kernel's big lock is held while a program is loaded, so parallel
  builds (`make -j`) load their compilers one at a time.

## 9.6. Porting software

Most portable C programs build with few changes, since musl and
Inix's C library layer present a Linux-like, POSIX system.  Clang sees
Inix as Linux with musl (the target triple is
`x86_64-inix-linux-musl` or `aarch64-inix-linux-musl`), so configure
scripts work with `--host`.  What to watch for:

- **epoll sets after `fork`.**  `fork`, `vfork` and `exec` are as on
  Unix, but an epoll set is each process's own after a fork, rather
  than one instance shared (Chapter 19).
- **Shared libraries.**  Programs are linked against libc.so, the
  dynamic linker too (Section 19.5.3).  The ports' own libraries are
  mostly static, and `devel/pkgconf`'s `pkg-config` gives static link
  flags by default; those whose objects must be one in a program are
  shared (Wayland's, cairo, libinput, Mesa's: the recipe's
  `libraries=shared`).  `-static` links a program statically, as
  `devel/llvm` is.
- **Rust.**  Rust programs and libraries are built by the host's Rust
  (`make host-tools`), for Inix as for Linux with musl, linked against
  libc.so; Cargo fetches their crates, by `Cargo.lock`, while the port
  is configured.  `style=cargo` builds a Rust program
  (`textproc/ripgrep`); `rust=yes` gives Cargo's settings to a port
  that runs it some other way (`graphics/librsvg`, through Meson).
  There is no Rust on Inix itself yet.
- **Programs run while building.**  A build that runs what it builds
  (Meson's checks, GObject introspection's scanner) runs it on Inix: in
  a virtual machine (`vm=yes` in the recipe), which boots, on QEMU,
  the base system of the build's own configuration (`make runner`),
  with the build directory shared with it at the same path, by 9P.
  `ports/Mk/vm-exec.sh` is Meson's exe wrapper; each port has its own
  machine, booted when first wanted (in a second or so) and stopped
  when the port is built.
- **GObject introspection.**  The ports that describe their libraries
  for other languages (`.gir` files and typelibs) do so with the host's
  `g-ir-scanner` and `g-ir-compiler` (`make host-tools`), which
  `port.sh` wraps so that the scanner's programs run in the machine.
  `devel/glib-gir` is GLib's (its build again, once
  `devel/gobject-introspection` is there).
- **systemd's logind.**  Desktops that ask logind for their session
  and devices (Muffin, Cinnamon) have `sysutils/logind`, Inix's own:
  `org.freedesktop.login1` on the system bus, over the seat, with
  sd-login as `libsystemd`.  `logind-run` runs a program in a session
  of its own (logind(8)).
- **Linux interfaces.**  `epoll`, `eventfd`, `signalfd`, `timerfd` and
  `inotify` work (`inotify` on disk file systems: libc, Section
  19.7.2).
- **No shared, writable file mappings.**  `mmap` of a file with
  `MAP_SHARED` and write access fails with `ENODEV`.
- **The terminal** type is `inix` (`devel/ncurses` has its terminfo
  entry): cursor movement, erasing, bold, reverse and eight colours,
  but no scrolling regions or insertion.

The tree's [ports/README.md](../../ports/README.md) is the reference
for writing ports: the recipe's variables and hooks, `port.sh`'s
targets, the package format, and how the ports are tested.

## 9.7. Keeping ports up to date

The ports tree on Inix, `/src/ports`, is the one the disk image was
made with.  `port sync` brings it up to date from Inix's source
repository, as `/etc/port.conf` says, and shows what is outdated:

    # port sync
    ===> fetching https://github.com/maheshkhanwalkar/inix.git (main)
    ===> the ports tree is now from https://github.com/maheshkhanwalkar/inix.git 3f2c1a9
    curl           8.11.1       -> 8.12.0
    libdrm         2.4.124      -> 2.4.124_1
    # port upgrade

With `devel/git` installed, the tree comes from a shallow clone of the
repository's `ports/`, kept in `/var/db/port/git` and fetched again
each time.  Without it, it comes from a tarball of the source tree
(`tarball=` in `/etc/port.conf`, by HTTPS), or from one named:
`port sync /tmp/inix.tar.gz`.  Either way the new tree replaces the old
whole; root's distfiles, work and packages stay.

The ports follow the branch, which may need a newer system than the
one running: the tree says which release it needs at least
(`ports/Mk/base-version`), and `port sync` refuses one newer than
`uname -r`.  Upgrade the system first (`sysupgrade`, Section 5.13), or
take it anyway with `port -f sync`.

`port outdated` lists the installed packages whose ports have another
version or revision (`2.4.124_1`: a port changed, not its program), and
those no longer in the tree.  `port upgrade` builds and installs them,
each from a clean start, the ports they need first; or `port upgrade
curl`, the ones named.  One that fails to build leaves the old package
installed, and the rest go on.  See port(1).

