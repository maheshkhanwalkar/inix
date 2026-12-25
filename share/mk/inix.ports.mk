#
# The ports (ports/, see ports/README.md): other people's programs, built
# with the SDK into packages, and installed in the disk image's /local
# (CONFIG_IMAGE_PORTS).
#
#   make port P=lang/lua        lang/lua's package, in $(O)/packages
#   make host-tools             CMake and Ninja, for the ports that build
#                               with them, in build/host-tools
#
# A port is packaged again when a file of its own changes; PORT_FLAGS=-f
# makes it so anyway (after the SDK changed, say).  Distfiles are kept
# in build/distfiles, for every configuration.
#
PORTS_DISTDIR ?= build/distfiles
PORTS_PKGDIR  := $(O)/packages
PORTS_ENV      = SDK=$(abspath $(SDK)) DISTDIR=$(abspath $(PORTS_DISTDIR)) \
	WRKDIRPREFIX=$(abspath $(O))/ports PKGDIR=$(abspath $(PORTS_PKGDIR)) \
	PATH="$(CURDIR)/build/host-tools/bin:$$PATH"
PORT_SH        = $(PORTS_ENV) sh ports/Mk/port.sh $(PORT_FLAGS)
IMAGE_PORTS   := $(call unquote,$(CONFIG_IMAGE_PORTS))

# A port's package, as a stamp that make can date.
port-stamp = $(O)/ports/$(1)/.packaged
define port-rule
$(call port-stamp,$(1)): $$(shell find ports/$(1) -type f) ports/Mk/port.sh \
		ports/Mk/config.site | $(SDK_FILES)
	$(Q)$$(PORT_SH) package $(1)
	$(Q)touch $$@
endef
$(foreach p,$(sort $(IMAGE_PORTS) $(P)),$(eval $(call port-rule,$(p))))

.PHONY: port host-tools
port: $(if $(P),$(call port-stamp,$(P)))
	$(if $(P),,$(error which port? make port P=category/name))

host-tools:
	python3 -m venv build/host-tools
	build/host-tools/bin/pip install -q cmake ninja
