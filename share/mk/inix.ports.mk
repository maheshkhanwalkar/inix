#
# The ports (ports/, see ports/README.md): other people's programs, built
# with the SDK into packages, and installed in the disk image's /local
# (CONFIG_IMAGE_PORTS).
#
#   make port P=lang/lua        lang/lua's package, in $(O)/packages
#   make host-tools             CMake, Meson and Ninja, for the ports that
#                               build with them, and Python's Mako, PyYAML
#                               and packaging (Mesa's generators), in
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
PORTS_ENV      = MAKEFLAGS= MFLAGS= \
	SDK=$(abspath $(SDK)) DISTDIR=$(abspath $(PORTS_DISTDIR)) \
	WRKDIRPREFIX=$(abspath $(O))/ports PKGDIR=$(abspath $(PORTS_PKGDIR)) \
	PATH="$(CURDIR)/build/host-tools/bin:$$PATH"
PORT_SH        = $(PORTS_ENV) sh ports/Mk/port.sh $(PORT_FLAGS)
HOST_CMAKE    := build/host-tools/bin/cmake
HOST_MESON    := build/host-tools/bin/meson
HOST_MAKO     := build/host-tools/bin/mako-render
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
		 $(if $(shell grep -l '^style=meson' ports/$(1)/recipe),$(HOST_MESON) $(HOST_MAKO))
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

host-tools: $(HOST_CMAKE) $(HOST_MESON) $(HOST_MAKO)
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
