#
# User space: the C library, programs and the initrd.
#
# Programs are declared in bin/files.mk, sbin/files.mk, ... as
#
#   PROGS += servers/vfs
#   servers/vfs_SRCS := servers/vfs/vfs.c
#   servers/vfs_DEST := sbin/vfs        (default: the program's name)
#   servers/vfs_LIBS := libfs           (besides libc)
#
# and installed into $(DESTDIR).  A program's manual page sits beside
# its source (bin/ls/ls.1) and is installed in /share/man/man1.  Libraries are lib/<name>, with their
# sources listed in lib/<name>/files.mk as <name>-y.  The initrd is a
# ustar archive of $(DESTDIR), which also gets the files in etc/.
#
DESTDIR := $(O)/destdir
INITRD  := $(O)/initrd.tar

# <sys/...> for user code is the kernel's sys/sys, as in BSD.  The
# kernel's interface is <inix/sys/...> too, for code built with a C
# library that has its own <sys/...>.
USER_SYS_LINK := $(O)/usr/include/sys $(O)/usr/include/inix/sys
$(USER_SYS_LINK):
	@mkdir -p $(dir $@)
	$(Q)ln -sfn $(CURDIR)/sys/sys $@

USER_CFLAGS := $(BASE_CFLAGS) $(USER_MD_CFLAGS) -nostdinc \
	-isystem $(shell $(CC) -print-file-name=include) \
	-Iinclude -I$(O)/usr/include -Icommon
USER_LDS    := lib/csu/$(MACHINE)/ld.script
USER_LIBGCC := $(if $(CONFIG_TOOLCHAIN_GCC),$(shell $(CC) -print-libgcc-file-name))

$(O)/user/%.c.o: %.c $(CONFIG_H) | $(MACHINE_LINK) $(USER_SYS_LINK)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(USER_CFLAGS) -c $< -o $@

$(O)/user/%.S.o: %.S $(CONFIG_H) | $(MACHINE_LINK) $(USER_SYS_LINK)
	@mkdir -p $(dir $@)
	@echo "  AS      $<"
	$(Q)$(CC) $(USER_CFLAGS) -c $< -o $@

CRT0 := $(O)/user/lib/csu/$(MACHINE)/crt0.S.o

# Libraries.  Each is built under a temporary name so that objects
# dropped from its list do not linger in the archive.
LIBRARIES := libc libfs libpci libman libkbd libtty libdraw libgui libui
define user-lib
include lib/$(1)/files.mk
$(O)/lib/$(1).a: $$(patsubst %,$(O)/user/%.o,$$($(1)-y))
	@mkdir -p $$(dir $$@)
	@echo "  AR      $$@"
	$(Q)$(AR) rcs $$@.new $$^ && mv $$@.new $$@
endef
$(foreach l,$(LIBRARIES),$(eval $(call user-lib,$(l))))

# The C library to come: musl with Inix's system interface.
include lib/libc/musl.mk

# Programs; optional ones are added to PROGS-y by their configuration option.
PROGS :=
PROGS-y :=
include sbin/files.mk
include bin/files.mk
include servers/files.mk
include drivers/files.mk
include tools/test/files.mk
PROGS += $(PROGS-y)

# (A program with <prog>_LIBC := musl is built with musl instead: see musl.mk.)
define user-prog
$(1)_DEST ?= $(1)
$(1)_OBJDIR := $(if $(filter musl,$($(1)_LIBC)),$(O)/muser,$(O)/user)
$(1)_ARCHIVES := $(foreach l,$($(1)_LIBS),$(O)/lib/$(l).a) \
	$(if $(filter musl,$($(1)_LIBC)),$(LIBC_A),$(O)/lib/libc.a)
$(O)/user/$(1)/$(notdir $(1)): $(patsubst %,$$($(1)_OBJDIR)/%.o,$($(1)_SRCS)) $(CRT0) $$($(1)_ARCHIVES) $(USER_LDS)
	@mkdir -p $$(dir $$@)
	@echo "  LD      $$@"
	$(Q)$(LD) -nostdlib -static -z noexecstack -T $(USER_LDS) -o $$@ \
		$(CRT0) $(patsubst %,$$($(1)_OBJDIR)/%.o,$($(1)_SRCS)) $$($(1)_ARCHIVES) $(USER_LIBGCC)

$(DESTDIR)/$$($(1)_DEST): $(O)/user/$(1)/$(notdir $(1))
	@mkdir -p $$(dir $$@)
	@echo "  INSTALL $$($(1)_DEST)"
	$(Q)$(OBJCOPY) --strip-debug $$< $$@
INSTALLED += $(DESTDIR)/$$($(1)_DEST)
endef
INSTALLED :=
$(foreach p,$(PROGS),$(eval $(call user-prog,$(p))))

# Configuration files and directories of the root file system.
ETC_FILES := $(shell find etc -type f 2>/dev/null)
# (/etc/shadow, with the password hashes, is root's alone; so is the
# reading of /etc/sudoers.)
$(DESTDIR)/etc/%: etc/%
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
	$(Q)$(if $(filter etc/shadow,$<),chmod 600 $@)
	$(Q)$(if $(filter etc/sudoers,$<),chmod 440 $@)
INSTALLED += $(addprefix $(DESTDIR)/,$(ETC_FILES))

# Manual pages, wherever they are: name.<section> goes to share/man/man<section>.
MAN_PAGES := $(shell find bin sbin servers lib share/man -name '*.[1-9]' 2>/dev/null)
man-dest = $(DESTDIR)/share/man/man$(patsubst .%,%,$(suffix $(1)))/$(notdir $(1))
define man-page
$(call man-dest,$(1)): $(1)
	@mkdir -p $$(dir $$@)
	$(Q)cp $$< $$@
INSTALLED += $(call man-dest,$(1))
endef
$(foreach m,$(MAN_PAGES),$(eval $(call man-page,$(m))))

# Keymaps (keymap(5)), in /share/keymaps.
KEYMAPS := $(wildcard share/keymaps/*)
$(DESTDIR)/share/keymaps/%: share/keymaps/%
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
INSTALLED += $(addprefix $(DESTDIR)/,$(KEYMAPS))

# Fonts, with their licence, in /share/fonts.
FONTS := $(wildcard share/fonts/*)
$(DESTDIR)/share/fonts/%: share/fonts/%
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
INSTALLED += $(addprefix $(DESTDIR)/,$(FONTS))

ROOT_DIRS := boot data home mnt root tmp

$(INITRD): $(INSTALLED)
	@echo "  TAR     $@"
	$(Q)mkdir -p $(addprefix $(DESTDIR)/,$(ROOT_DIRS))
	$(Q)tar --format=ustar --owner=0 --group=0 --sort=name \
		-C $(DESTDIR) -cf $@ .

.PHONY: userland
userland: $(INITRD)
all: $(INITRD)
