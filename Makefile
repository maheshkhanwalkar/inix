#
# Inix top-level Makefile.
#
#   make defconfig      create .config with the default options
#   make menuconfig     change options interactively
#   make                build everything
#   make clean          remove the build directory
#
# The build is non-recursive: every component contributes a build.mk
# fragment that is included below, so make sees the whole dependency graph.
#

.DEFAULT_GOAL := all
O       ?= build
CONFIG  := .config
KCONFIG := python3 scripts/kconfig/kconfig.py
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

unquote = $(patsubst "%",%,$(1))
ARCH    := $(call unquote,$(CONFIG_ARCH))
CROSS   := $(call unquote,$(CONFIG_CROSS_COMPILE))

ifeq ($(CONFIG_TOOLCHAIN_CLANG),y)
CC      := clang --target=$(ARCH)-unknown-elf
else
CC      := $(CROSS)gcc
endif
LD      := $(CROSS)ld
AR      := $(CROSS)ar
OBJCOPY := $(CROSS)objcopy

# Flags shared by every piece of code we build.
BASE_CFLAGS := -std=gnu11 -ffreestanding -fno-stack-protector -fno-common \
	-Wall -Wextra -Wno-unused-parameter -Wstrict-prototypes \
	$(call unquote,$(CONFIG_OPT_FLAGS)) \
	$(if $(CONFIG_DEBUG_INFO),-g) $(if $(CONFIG_WERROR),-Werror) \
	-Iinclude -I$(O)/include -include generated/config.h -MMD -MP

# Per-architecture flags and helpers (sets KERNEL_ARCH_CFLAGS, etc).
-include mk/arch-$(ARCH).mk

# ------------------------------------------------------------ components

.PHONY: all clean distclean help
all:

include boot/build.mk
include kernel/build.mk
include mk/image.mk

clean:
	rm -rf $(O)
distclean: clean
	rm -f $(CONFIG) $(CONFIG).old

help:
	@sed -n '3,9p' Makefile | sed 's/^# \{0,1\}//'

# Pull in compiler-generated header dependencies.
-include $(shell find $(O) -name '*.d' 2>/dev/null)
