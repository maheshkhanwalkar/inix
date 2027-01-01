#
# The ports (ports/, see ports/README.md): other people's programs, built
# with the SDK into packages, and installed in the disk image's /local
# (CONFIG_IMAGE_PORTS).
#
#   make port P=lang/lua        lang/lua's package, in $(O)/packages
#   make runner                 the image of the virtual machine that the
#                               ports' builds run Inix's programs in
#                               (vm=yes; made when such a port is built)
#   make host-tools             CMake, Meson and Ninja, for the ports that
#                               build with them, Python's Mako, PyYAML
#                               and packaging (Mesa's generators), and
#                               GLib's tools (glib-compile-resources, ...,
#                               for the ports built on GLib), GObject
#                               introspection's (g-ir-scanner, ...),
#                               gperf (for fontconfig), cvt (Muffin's
#                               list of modes), Rust (rustc and
#                               Cargo, for the ports in Rust), and Zig
#                               (for the ports in Zig), in
#                               build/host-tools (made when such a port is
#                               built, if not there)
#
# A port is packaged again when a file of its own changes; PORT_FLAGS=-f
# makes it so anyway (after the SDK changed, say).  Distfiles are kept
# in build/distfiles, for every configuration.
#
PORTS_DISTDIR ?= build/distfiles
PORTS_PKGDIR  := $(O)/packages
# (Not our MAKEFLAGS: its variables, O= say, would be the ports' makes'.)
# Meson finds the host's GLib (build/host-tools) for what it runs as it
# builds: PKG_CONFIG_PATH_FOR_BUILD is for the build machine alone.
PORTS_ENV      = MAKEFLAGS= MFLAGS= \
	SDK=$(abspath $(SDK)) DISTDIR=$(abspath $(PORTS_DISTDIR)) \
	WRKDIRPREFIX=$(abspath $(O))/ports PKGDIR=$(abspath $(PORTS_PKGDIR)) \
	PATH="$(CURDIR)/build/host-tools/bin:$$PATH" \
	PKG_CONFIG_PATH_FOR_BUILD="$(CURDIR)/build/host-tools/lib/pkgconfig" \
	VM_RUNNER=$(abspath $(RUNNER))
PORT_SH        = $(PORTS_ENV) sh ports/Mk/port.sh $(PORT_FLAGS)
HOST_CMAKE    := build/host-tools/bin/cmake
HOST_MESON    := build/host-tools/bin/meson
HOST_MAKO     := build/host-tools/bin/mako-render
HOST_GLIB     := build/host-tools/bin/glib-compile-resources
HOST_GPERF    := build/host-tools/bin/gperf
HOST_CVT      := build/host-tools/bin/cvt
HOST_GI       := build/host-tools/bin/g-ir-scanner
HOST_RUST     := build/host-tools/rust/.installed
HOST_CBINDGEN := build/host-tools/bin/cbindgen
HOST_SASSC    := build/host-tools/bin/sassc
HOST_ZIG      := build/host-tools/zig/.installed
# What building ports on Inix wants (CONFIG_IMAGE_PORTS_BUILD): the
# compiler and the C library, make, and awk, which configure scripts use.
PORTS_TOOLCHAIN := devel/sysroot devel/llvm devel/bmake lang/onetrue-awk
IMAGE_PORTS   := $(call unquote,$(CONFIG_IMAGE_PORTS))
ifeq ($(CONFIG_IMAGE_PORTS_BUILD),y)
IMAGE_PORTS   := $(filter-out $(PORTS_TOOLCHAIN),$(IMAGE_PORTS)) $(PORTS_TOOLCHAIN)
endif
# The firmware of the drivers that load it, and the supplicant, if asked for.
ifeq ($(CONFIG_IWM_FIRMWARE),y)
IMAGE_PORTS   := $(filter-out net/iwm-firmware,$(IMAGE_PORTS)) net/iwm-firmware
endif
ifeq ($(CONFIG_WPA_SUPPLICANT),y)
IMAGE_PORTS   := $(filter-out net/wpa_supplicant,$(IMAGE_PORTS)) net/wpa_supplicant
endif
IMAGE_PORTS   := $(strip $(IMAGE_PORTS))

# The ports' runner: a virtual machine that runs, for the builds of the
# ports that run what they build (a recipe's vm=yes), Inix's programs
# (ports/Mk/vm-exec.sh, Meson's exe wrapper).  Its image is the base
# system (DESTDIR, without /src or /local) with two 9P shares mounted
# by its /etc/fstab: the build's directory (O=), at the same path, and
# the machine's own (vm-exec.sh's VM_DIR), at /vm, whose jobs
# ports/Mk/vm-jobs.sh runs (a service of /etc/svc.conf).  qemu.sh DIR
# boots it, in the background, in DIR: QEMU's flags as make run's, with
# this disk, DIR's copy of the firmware's variables, and the console in
# DIR/console.log.
RUNNER       := $(O)/runner
RUNNER_IMAGE := $(RUNNER)/disk.img
RUNNER_QEMU  = $(subst $(IMAGE),$(abspath $(RUNNER_IMAGE)),$(subst $(QEMU_DEPS),"$$d/vars.fd",\
	$(subst -serial stdio,-serial file:"$$d/console.log",$(subst -m $(QEMU_MEM),-m 2G,$(QEMU_FLAGS)))))
$(RUNNER_IMAGE): $(EFIBOOT_EFI) $(KERNEL_ELF) $(INITRD) $(INSTALLED) tools/mkimage.sh \
		ports/Mk/vm-jobs.sh $(CONFIG) $(QEMU_DEPS)
	@echo "  IMAGE   $@"
	$(Q)[ "$(CONFIG_DRV_9P)" = y ] || { echo "the runner wants the 9p driver (CONFIG_DRV_9P)" >&2; exit 1; }
	$(Q)rm -rf $(RUNNER)/esp $(RUNNER)/root
	$(Q)mkdir -p $(RUNNER)/esp/EFI/BOOT $(RUNNER)/esp/inix
	$(Q)cp $(EFIBOOT_EFI) $(RUNNER)/esp/EFI/BOOT/
	$(Q)cp $(KERNEL_ELF) $(RUNNER)/esp/inix/inix
	$(Q)$(if $(INITRD),cp $(INITRD) $(RUNNER)/esp/inix/initrd.tar)
	$(Q)cp -a $(DESTDIR) $(RUNNER)/root
	$(Q)mkdir -p $(RUNNER)/root$(abspath $(O)) $(RUNNER)/root/vm $(RUNNER)/root/var/log \
		$(RUNNER)/root/var/run $(RUNNER)/root/var/crash
	$(Q)chmod 1777 $(RUNNER)/root/tmp
	$(Q)cp ports/Mk/vm-jobs.sh $(RUNNER)/root/sbin/vm-jobs
	$(Q)printf 'o\t%s\t9p\trw\t0 0\nvm\t/vm\t9p\trw\t0 0\n' $(abspath $(O)) >> $(RUNNER)/root/etc/fstab
	$(Q)printf '\nvmjobs  needs=/vm/jobs  sh /sbin/vm-jobs /vm\n' >> $(RUNNER)/root/etc/svc.conf
	$(Q)tools/mkimage.sh $@ 33 $(RUNNER)/esp 128 $(RUNNER)/root /dev/null \
		$(or $(call unquote,$(CONFIG_IMAGE_ROOT_FS)),ext4)
	$(Q)rm -rf $(RUNNER)/esp $(RUNNER)/root
	$(Q)cp $(QEMU_DEPS) $(RUNNER)/vars.fd
	$(Q)printf '%s\n' '#!/bin/sh' '# Boot the ports'"'"' runner in DIR (inix.ports.mk).' \
		'd=$$1' 'exec $(QEMU) $(RUNNER_QEMU) -display none -snapshot -daemonize -pidfile "$$d/qemu.pid" \' \
		'	-virtfs local,path=$(abspath $(O)),mount_tag=o,security_model=none,id=o \' \
		'	-virtfs local,path="$$d",mount_tag=vm,security_model=none,id=vm' > $(RUNNER)/qemu.sh

# A port's package, and its installation in the SDK (for the ports built
# with it: its depends, from the recipe's line), as stamps that make can
# date.  Through make, a port's depends are packaged and installed one at
# a time, before it is configured.
port-stamp     = $(O)/ports/$(1)/.packaged
port-sdk-stamp = $(O)/ports/$(1)/.in-sdk
port-deps      = $(shell sed -n 's/^depends=//p' ports/$(1)/recipe | tr -d '"')
port-closure   = $(foreach d,$(call port-deps,$(1)),$(call port-closure,$(d)) $(d))
port-cmake     = $(if $(shell grep -l '^style=cmake' ports/$(1)/recipe),$(HOST_CMAKE)) \
		 $(if $(shell grep -l '^style=meson' ports/$(1)/recipe),$(HOST_MESON) $(HOST_MAKO)) \
		 $(if $(filter devel/glib,$(call port-closure,$(1))),$(HOST_GLIB)) \
		 $(if $(filter devel/gobject-introspection,$(1) $(call port-closure,$(1))),$(HOST_GI)) \
		 $(if $(filter x11-fonts/fontconfig,$(1)),$(HOST_GPERF)) \
		 $(if $(filter x11-wm/muffin,$(1)),$(HOST_CVT)) \
		 $(if $(filter lang/spidermonkey,$(1)),$(HOST_CBINDGEN)) \
		 $(if $(filter x11/cinnamon,$(1)),$(HOST_SASSC)) \
		 $(if $(shell grep -l -e '^style=cargo' -e '^rust=yes' ports/$(1)/recipe),$(HOST_RUST)) \
		 $(if $(shell grep -l '^style=zig' ports/$(1)/recipe),$(HOST_ZIG)) \
		 $(if $(shell grep -l '^vm=yes' ports/$(1)/recipe),$(RUNNER_IMAGE))
define port-rule
$(call port-stamp,$(1)): $$(shell find ports/$(1) -type f) ports/Mk/port.sh \
		ports/Mk/config.site $(foreach d,$(call port-deps,$(1)),$(call port-sdk-stamp,$(d))) \
		| $(SDK_FILES) $(call port-cmake,$(1))
	$(Q)$$(PORT_SH) package $(1)
	$(Q)mkdir -p $$(@D) && touch $$@
$(call port-sdk-stamp,$(1)): $(call port-stamp,$(1))
	$(Q)$$(PORT_SH) install $(1)
	$(Q)touch $$@
endef
PORTS := $(sort $(foreach p,$(IMAGE_PORTS) $(P),$(p) $(call port-closure,$(p))))
$(foreach p,$(PORTS),$(eval $(call port-rule,$(p))))

# devel/sysroot is the SDK's sysroot: packaged again whenever that changes.
$(call port-stamp,devel/sysroot): $(SDK_FILES)
$(call port-stamp,devel/sysroot): PORT_FLAGS = -f

.PHONY: port host-tools runner
runner: $(RUNNER_IMAGE)
port: $(if $(P),$(call port-stamp,$(P)))
	$(if $(P),,$(error which port? make port P=category/name))

host-tools: $(HOST_CMAKE) $(HOST_MESON) $(HOST_MAKO) $(HOST_GLIB) $(HOST_GPERF) $(HOST_CVT) $(HOST_GI) \
	$(HOST_RUST) $(HOST_CBINDGEN) $(HOST_SASSC) $(HOST_ZIG)
$(HOST_CMAKE):
	@echo "  GEN     build/host-tools (CMake and Ninja)"
	$(Q)python3 -m venv build/host-tools
	$(Q)build/host-tools/bin/pip install -q cmake ninja
$(HOST_MESON): | $(HOST_CMAKE)
	@echo "  GEN     build/host-tools (Meson)"
	$(Q)build/host-tools/bin/pip install -q meson
$(HOST_MAKO): | $(HOST_CMAKE)
	@echo "  GEN     build/host-tools (Mako, PyYAML and packaging)"
	$(Q)build/host-tools/bin/pip install -q mako pyyaml packaging

# GLib's tools that are programs (glib-compile-resources and
# glib-compile-schemas: the ports above GLib run them as they build),
# from devel/glib's distfile, built for the host and linked statically
# (the host's own GLib, if any, may be older).  Its regular expressions
# are PCRE2's, which Meson fetches if the host has not.  (The tools that
# are Python, glib-mkenums and the rest, are found the same way.)
HOST_GLIB_VERSION = $(shell sed -n 's/^version=//p' ports/devel/glib/recipe)
$(HOST_GLIB): ports/devel/glib/recipe ports/devel/glib/distinfo | $(HOST_MESON)
	@echo "  GEN     build/host-tools (GLib's tools)"
	$(Q)$(PORT_SH) fetch devel/glib && $(PORT_SH) checksum devel/glib
	$(Q)rm -rf build/host-tools/glib && mkdir -p build/host-tools/glib
	$(Q)tar -xJf $(PORTS_DISTDIR)/glib-$(HOST_GLIB_VERSION).tar.xz \
		-C build/host-tools/glib --strip-components=1
	$(Q)cd build/host-tools/glib && PATH="$(CURDIR)/build/host-tools/bin:$$PATH" \
		meson setup _build --prefix=$(CURDIR)/build/host-tools --libdir=lib \
		--buildtype=release --default-library=static -Dforce_fallback_for=pcre2 \
		-Dtests=false -Dnls=disabled -Dselinux=disabled -Dxattr=false \
		-Dlibmount=disabled -Dman-pages=disabled -Ddocumentation=false \
		-Dintrospection=disabled -Dsysprof=disabled -Dlibelf=disabled > /dev/null
	$(Q)PATH="$(CURDIR)/build/host-tools/bin:$$PATH" \
		meson install --quiet -C build/host-tools/glib/_build > /dev/null
	$(Q)touch $@

# GObject introspection's tools (g-ir-scanner, Python's, and
# g-ir-compiler), for the ports that describe their libraries' types
# for other languages, from devel/gobject-introspection's distfile,
# built for the host against GLib's static libraries above: their own
# libgirepository is found by its path (rpath), not the host's.  The
# scanner wants setuptools (distutils).  port.sh wraps them for Inix.
HOST_GI_VERSION = $(shell sed -n 's/^version=//p' ports/devel/gobject-introspection/recipe)
$(HOST_GI): ports/devel/gobject-introspection/recipe ports/devel/gobject-introspection/distinfo \
		| $(HOST_GLIB)
	@echo "  GEN     build/host-tools (GObject introspection's tools)"
	$(Q)build/host-tools/bin/pip install -q setuptools
	$(Q)$(PORT_SH) fetch devel/gobject-introspection && $(PORT_SH) checksum devel/gobject-introspection
	$(Q)rm -rf build/host-tools/gi && mkdir -p build/host-tools/gi
	$(Q)tar -xJf $(PORTS_DISTDIR)/gobject-introspection-$(HOST_GI_VERSION).tar.xz \
		-C build/host-tools/gi --strip-components=1
	$(Q)cd build/host-tools/gi && PATH="$(CURDIR)/build/host-tools/bin:$$PATH" \
		PKG_CONFIG_PATH="$(CURDIR)/build/host-tools/lib/pkgconfig" \
		LDFLAGS="-Wl,-rpath,$(CURDIR)/build/host-tools/lib" \
		meson setup _build --prefix=$(CURDIR)/build/host-tools --libdir=lib \
		--buildtype=release -Dbuild_introspection_data=false -Dtests=false \
		-Dcairo=disabled -Ddoctool=disabled -Dgtk_doc=false > /dev/null
	$(Q)PATH="$(CURDIR)/build/host-tools/bin:$$PATH" \
		meson install --quiet -C build/host-tools/gi/_build > /dev/null
	$(Q)touch $@

# gperf, for fontconfig's build, from devel/gperf's distfile.
HOST_GPERF_VERSION = $(shell sed -n 's/^version=//p' ports/devel/gperf/recipe)
$(HOST_GPERF): ports/devel/gperf/recipe ports/devel/gperf/distinfo | $(HOST_CMAKE)
	@echo "  GEN     build/host-tools (gperf)"
	$(Q)$(PORT_SH) fetch devel/gperf && $(PORT_SH) checksum devel/gperf
	$(Q)rm -rf build/host-tools/gperf && mkdir -p build/host-tools/gperf
	$(Q)tar -xzf $(PORTS_DISTDIR)/gperf-$(HOST_GPERF_VERSION).tar.gz \
		-C build/host-tools/gperf --strip-components=1
	$(Q)cd build/host-tools/gperf && ./configure -q --prefix=$(CURDIR)/build/host-tools && \
		env MAKEFLAGS= MFLAGS= make -s && env MAKEFLAGS= MFLAGS= make -s install > /dev/null
	$(Q)touch $@

# cvt (VESA's timings for a mode), whose modelines Muffin's build makes
# its list of modes from, from x11/libxcvt's distfile.
HOST_CVT_VERSION = $(shell sed -n 's/^version=//p' ports/x11/libxcvt/recipe)
$(HOST_CVT): ports/x11/libxcvt/recipe ports/x11/libxcvt/distinfo | $(HOST_MESON)
	@echo "  GEN     build/host-tools (cvt)"
	$(Q)$(PORT_SH) fetch x11/libxcvt && $(PORT_SH) checksum x11/libxcvt
	$(Q)rm -rf build/host-tools/libxcvt && mkdir -p build/host-tools/libxcvt
	$(Q)tar -xJf $(PORTS_DISTDIR)/libxcvt-$(HOST_CVT_VERSION).tar.xz \
		-C build/host-tools/libxcvt --strip-components=1
	$(Q)cd build/host-tools/libxcvt && PATH="$(CURDIR)/build/host-tools/bin:$$PATH" \
		meson setup _build --prefix=$(CURDIR)/build/host-tools --libdir=lib \
		--buildtype=release --default-library=static > /dev/null
	$(Q)PATH="$(CURDIR)/build/host-tools/bin:$$PATH" \
		meson install --quiet -C build/host-tools/libxcvt/_build > /dev/null
	$(Q)touch $@

# sassc (Sass to CSS), which Cinnamon's build compiles its theme with,
# from textproc/sassc's distfiles (LibSass's and its own).
HOST_SASSC_VERSION = $(shell sed -n 's/^version=//p' ports/textproc/sassc/recipe)
HOST_LIBSASS_VERSION = $(shell sed -n 's/^libsass_version=//p' ports/textproc/sassc/recipe)
$(HOST_SASSC): ports/textproc/sassc/recipe ports/textproc/sassc/distinfo
	@echo "  GEN     build/host-tools (sassc)"
	$(Q)$(PORT_SH) fetch textproc/sassc && $(PORT_SH) checksum textproc/sassc
	$(Q)rm -rf build/host-tools/sassc && mkdir -p build/host-tools/sassc
	$(Q)tar -xzf $(PORTS_DISTDIR)/libsass-$(HOST_LIBSASS_VERSION).tar.gz -C build/host-tools/sassc
	$(Q)tar -xzf $(PORTS_DISTDIR)/sassc-$(HOST_SASSC_VERSION).tar.gz -C build/host-tools/sassc
	$(Q)cd build/host-tools/sassc/sassc-$(HOST_SASSC_VERSION) && env MAKEFLAGS= MFLAGS= make -s \
		SASS_LIBSASS_PATH=$(CURDIR)/build/host-tools/sassc/libsass-$(HOST_LIBSASS_VERSION) \
		LIBSASS_VERSION=$(HOST_LIBSASS_VERSION) SASSC_VERSION=$(HOST_SASSC_VERSION) BUILD=static \
		EXTRA_CXXFLAGS=-w \
		> /dev/null
	$(Q)mkdir -p build/host-tools/bin && \
		cp build/host-tools/sassc/sassc-$(HOST_SASSC_VERSION)/bin/sassc $@
	$(Q)rm -rf build/host-tools/sassc

# cbindgen (C headers for Rust's functions), which SpiderMonkey's build
# runs, built by Cargo from crates.io: this version, with the crates its
# Cargo.lock names, by their checksums (cached with the distfiles, as the
# Rust ports' crates are).
HOST_CBINDGEN_VERSION = 0.29.4
$(HOST_CBINDGEN): | $(HOST_RUST)
	@echo "  GEN     build/host-tools (cbindgen)"
	$(Q)CARGO_HOME=$(abspath $(PORTS_DISTDIR))/cargo CARGO_TARGET_DIR=$(CURDIR)/build/host-tools/cbindgen \
		PATH="$(CURDIR)/build/host-tools/bin:$$PATH" cargo install --quiet --locked --no-track \
		--version $(HOST_CBINDGEN_VERSION) --root $(CURDIR)/build/host-tools cbindgen
	$(Q)rm -rf build/host-tools/cbindgen

# Rust, for the host, with the standard library for Inix's machines as
# Linux's with musl (Inix's C library is musl, and takes Linux's system
# calls), and cargo-c: the downloads of ports/Mk/rust.sums (a URL's
# #name is the file's), checked, in build/host-tools/rust.  Programs for
# Inix link against libc.so (port.sh says how); Rust's unwinder, which
# on Linux is libgcc_s.so, is its own LLVM libunwind, linked in:
# libgcc_s.a is it, and libunwind.a, as a static build names it (which
# is what Meson asks rustc for: librsvg's).
$(HOST_RUST): ports/Mk/rust.sums
	@echo "  GEN     build/host-tools (Rust)"
	$(Q)mkdir -p $(PORTS_DISTDIR)
	$(Q)grep -v '^#' ports/Mk/rust.sums | while read sum url; do \
		f=$${url##*/}; f=$${f##*\#}; url=$${url%\#*}; \
		if [ ! -f $(PORTS_DISTDIR)/$$f ]; then \
			curl -fsSL --retry 2 -o $(PORTS_DISTDIR)/$$f.part "$$url" && \
			mv $(PORTS_DISTDIR)/$$f.part $(PORTS_DISTDIR)/$$f || exit 1; \
		fi; \
		echo "$$sum  $(PORTS_DISTDIR)/$$f" | sha256sum --quiet -c || exit 1; \
	done
	$(Q)rm -rf build/host-tools/rust build/host-tools/rust-src && mkdir -p build/host-tools/rust-src
	$(Q)grep -v '^#' ports/Mk/rust.sums | while read sum url; do \
		f=$${url##*/}; f=$${f##*\#}; d=build/host-tools/rust-src/$${f%%.tar.*}; \
		mkdir -p $$d && tar -xf $(PORTS_DISTDIR)/$$f -C $$d || exit 1; \
	done
	$(Q)for d in build/host-tools/rust-src/rust-*/*/; do \
		c=$$(case $$d in */rust-std-*) cat $$d/components ;; \
			*) echo rustc,cargo,$$(grep '^rust-std' $$d/components) ;; esac); \
		sh $$d/install.sh --prefix=$(CURDIR)/build/host-tools/rust --components=$$c \
			--disable-ldconfig > /dev/null || exit 1; \
	done
	$(Q)cp build/host-tools/rust-src/cargo-c-*/cargo-* build/host-tools/rust/bin/
	$(Q)for t in build/host-tools/rust/lib/rustlib/*-linux-musl/; do \
		mkdir -p $${t}lib/inix && ln -sf ../self-contained/libunwind.a $${t}lib/inix/libgcc_s.a && \
		ln -sf ../self-contained/libunwind.a $${t}lib/inix/libunwind.a; \
	done
	$(Q)rm -rf build/host-tools/rust-src
	$(Q)mkdir -p build/host-tools/bin
	$(Q)cd build/host-tools/bin && for p in ../rust/bin/*; do ln -sf $$p .; done
	$(Q)touch $@

# Zig, for the host (the ports in Zig, built across: there is no Zig on
# Inix), its standard library patched for Inix (ports/Mk/zig-inix.patch:
# a program linking musl makes Linux's system calls through the C
# library): the download of ports/Mk/zig.sums, checked, in
# build/host-tools/zig.
$(HOST_ZIG): ports/Mk/zig.sums ports/Mk/zig-inix.patch
	@echo "  GEN     build/host-tools (Zig)"
	$(Q)mkdir -p $(PORTS_DISTDIR)
	$(Q)grep -v '^#' ports/Mk/zig.sums | while read sum url; do \
		f=$${url##*/}; \
		if [ ! -f $(PORTS_DISTDIR)/$$f ]; then \
			curl -fsSL --retry 2 -o $(PORTS_DISTDIR)/$$f.part "$$url" && \
			mv $(PORTS_DISTDIR)/$$f.part $(PORTS_DISTDIR)/$$f || exit 1; \
		fi; \
		echo "$$sum  $(PORTS_DISTDIR)/$$f" | sha256sum --quiet -c || exit 1; \
		rm -rf build/host-tools/zig && mkdir -p build/host-tools/zig && \
		tar -xf $(PORTS_DISTDIR)/$$f --strip-components=1 -C build/host-tools/zig || \
			exit 1; \
	done
	$(Q)patch -s -p1 -d build/host-tools/zig < ports/Mk/zig-inix.patch
	$(Q)mkdir -p build/host-tools/bin
	$(Q)ln -sf ../zig/zig build/host-tools/bin/zig
	$(Q)touch $@
