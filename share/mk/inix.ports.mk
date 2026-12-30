#
# The ports (ports/, see ports/README.md): other people's programs, built
# with the SDK into packages, and installed in the disk image's /local
# (CONFIG_IMAGE_PORTS).
#
#   make port P=lang/lua        lang/lua's package, in $(O)/packages
#   make host-tools             CMake, Meson and Ninja, for the ports that
#                               build with them, Python's Mako, PyYAML
#                               and packaging (Mesa's generators), and
#                               GLib's tools (glib-compile-resources, ...,
#                               for the ports built on GLib), gperf (for
#                               fontconfig), and Rust (rustc and Cargo,
#                               for the ports in Rust), in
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
	PKG_CONFIG_PATH_FOR_BUILD="$(CURDIR)/build/host-tools/lib/pkgconfig"
PORT_SH        = $(PORTS_ENV) sh ports/Mk/port.sh $(PORT_FLAGS)
HOST_CMAKE    := build/host-tools/bin/cmake
HOST_MESON    := build/host-tools/bin/meson
HOST_MAKO     := build/host-tools/bin/mako-render
HOST_GLIB     := build/host-tools/bin/glib-compile-resources
HOST_GPERF    := build/host-tools/bin/gperf
HOST_RUST     := build/host-tools/rust/.installed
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
		 $(if $(filter x11-fonts/fontconfig,$(1)),$(HOST_GPERF)) \
		 $(if $(shell grep -l -e '^style=cargo' -e '^rust=yes' ports/$(1)/recipe),$(HOST_RUST))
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

.PHONY: port host-tools
port: $(if $(P),$(call port-stamp,$(P)))
	$(if $(P),,$(error which port? make port P=category/name))

host-tools: $(HOST_CMAKE) $(HOST_MESON) $(HOST_MAKO) $(HOST_GLIB) $(HOST_GPERF) $(HOST_RUST)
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
