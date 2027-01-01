#
# Inix top-level Makefile.
#
#   make defconfig      create .config with the default options
#   make menuconfig     change options interactively
#   make                build everything
#   make run            boot the disk image in QEMU
#   make sdk            the SDK, to build other programs for Inix
#   make dist           a release's sets, for sysupgrade(8), in O/dist
#   make port P=lang/lua    a port's package (ports/README.md)
#   make clean          remove the build directory
#
# The build is non-recursive: every component contributes a make fragment
# (sys/conf/files.mk, sys/arch/*/conf/files.*.mk, ...) that is included
# below, so make sees the whole dependency graph.
#
# Source tree layout (BSD style):
#
#   sys/            the kernel: kern/ (machine independent), vm/, dev/,
#                   sys/ (headers), arch/<machine>/ (machine dependent),
#                   stand/ (bootloader), conf/ (source lists)
#   common/         sources shared by the kernel, loader and libc
#   share/mk/       build system fragments
#   tools/          host tools (configuration, image building)
#

.DEFAULT_GOAL := all
O       ?= build
# Another machine's configuration can sit beside this one:
#   make CONFIG=.config.arm64 O=build/arm64 defconfig DEFCONFIG=sys/arch/arm64/conf/defconfig
CONFIG  ?= .config
export KCONFIG_CONFIG := $(CONFIG)
KCONFIG := python3 tools/kconfig/kconfig.py
Q       := $(if $(V),,@)

# Goals that work without a configuration.
CONFIG_GOALS := defconfig menuconfig olddefconfig savedefconfig help clean distclean

ifneq ($(filter-out $(CONFIG_GOALS),$(or $(MAKECMDGOALS),all)),)
ifeq ($(wildcard $(CONFIG)),)
$(error No $(CONFIG) found: run 'make defconfig' or 'make menuconfig' first)
endif
endif
-include $(CONFIG)

# ---------------------------------------------------------------- config

KCONFIG_FILES := $(shell find . -name Kconfig -not -path './$(O)/*')
CONFIG_H      := $(O)/include/generated/config.h

.PHONY: defconfig menuconfig olddefconfig savedefconfig
defconfig:
	$(Q)$(KCONFIG) defconfig $(DEFCONFIG)
menuconfig:
	$(Q)$(KCONFIG) menuconfig
olddefconfig:
	$(Q)$(KCONFIG) olddefconfig
savedefconfig:
	$(Q)$(KCONFIG) savedefconfig defconfig

# Keep .config in sync with the Kconfig files and regenerate the header.
$(CONFIG): $(KCONFIG_FILES)
	$(Q)$(KCONFIG) olddefconfig
$(CONFIG_H): $(CONFIG)
	$(Q)$(KCONFIG) genheader $@

# ------------------------------------------------------------- toolchain

# A Kconfig string's value, without its quotes (around one word or several).
unquote = $(patsubst "%,%,$(patsubst %",%,$(1)))
MACHINE := $(call unquote,$(CONFIG_ARCH))
CROSS   := $(call unquote,$(CONFIG_CROSS_COMPILE))

# Machine dependent settings (MACHINE_ARCH, compiler flags, QEMU, ...).
-include share/mk/inix.$(MACHINE).mk

ifeq ($(CONFIG_TOOLCHAIN_LLVM),y)
CC      := clang --target=$(MACHINE_ARCH)-unknown-elf
LD      := ld.lld
AR      := llvm-ar
OBJCOPY := llvm-objcopy
READELF := llvm-readelf
else
ifeq ($(CONFIG_TOOLCHAIN_CLANG),y)
CC      := clang --target=$(MACHINE_ARCH)-unknown-elf
else
CC      := $(CROSS)gcc
endif
LD      := $(CROSS)ld
AR      := $(CROSS)ar
OBJCOPY := $(CROSS)objcopy
READELF := $(CROSS)readelf
endif

CC_IS_CLANG := $(if $(findstring clang,$(CC)),y)

# <machine/...> resolves to sys/arch/$(MACHINE)/include, as in BSD.  (Made
# again if it points elsewhere: an O= built from another tree before.)
MACHINE_LINK := $(O)/include/machine
$(MACHINE_LINK):
	@mkdir -p $(dir $@)
	$(Q)ln -sfn $(CURDIR)/sys/arch/$(MACHINE)/include $@
ifneq ($(shell readlink $(MACHINE_LINK) 2>/dev/null),$(CURDIR)/sys/arch/$(MACHINE)/include)
.PHONY: $(MACHINE_LINK)
endif

# Flags shared by every piece of code we build.
BASE_CFLAGS := -std=gnu11 -ffreestanding -fno-stack-protector -fno-common \
	-Wall -Wextra -Wno-unused-parameter -Wstrict-prototypes \
	$(call unquote,$(CONFIG_OPT_FLAGS)) \
	$(if $(CONFIG_DEBUG_INFO),-g) $(if $(CONFIG_WERROR),-Werror) \
	-I$(O)/include -include generated/config.h -MMD -MP

# ------------------------------------------------------------ components

.PHONY: all clean distclean help
all:

# Without a configuration (make defconfig, ...) there is nothing to build.
ifneq ($(MACHINE),)
include sys/stand/efiboot/files.mk
include sys/Makefile.kern.mk
include share/mk/inix.user.mk
include share/mk/inix.sdk.mk
include share/mk/inix.ports.mk
include share/mk/inix.image.mk
endif

clean:
	rm -rf $(O)
distclean: clean
	rm -f $(CONFIG) $(CONFIG).old

help:
	@sed -n '3,11p' Makefile | sed 's/^# \{0,1\}//'

# Pull in compiler-generated header dependencies.
# Ours are foo.c.d and foo.S.d, beside the objects; not in the ports'
# work directories, nor (with O=build) the other trees kept in build/:
# other people's sources and builds.
DEP_PRUNE := $(addprefix $(O)/,ports src host-tools distfiles)
-include $(shell find $(O) $(foreach d,$(DEP_PRUNE),-path $(d) -prune -o) \
	\( -name '*.c.d' -o -name '*.S.d' \) -type f -print 2>/dev/null)
