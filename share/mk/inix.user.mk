#
# User space: the C library, programs and the initrd.
#
# Programs are declared in bin/files.mk, sbin/files.mk, ... as
#
#   PROGS += servers/vfs
#   servers/vfs_SRCS := servers/vfs/vfs.c
#   servers/vfs_DEST := sbin/vfs        (default: the program's name)
#   servers/vfs_LIBS := libfs           (besides the C library)
#   servers/vfs_CFLAGS := -I...         (its own, besides everyone's)
#
# and installed into $(DESTDIR).  A program's manual page sits beside
# its source (bin/ls/ls.1) and is installed in /share/man/man1.  Libraries are lib/<name>, with their
# sources listed in lib/<name>/files.mk as <name>-y (and flags of their
# own as <name>_CFLAGS).  The initrd is a ustar archive of $(DESTDIR),
# which also gets the files in etc/.
#
DESTDIR := $(O)/destdir
INITRD  := $(O)/initrd.tar

# The C library: musl, over Inix's system interface (lib/libc/musl.mk).
# Programs see Inix's own headers for <inix/...> and the kernel's
# interface as <inix/sys/...> (not as system headers, so that -MMD makes
# programs depend on them), musl's, lib/libc/include's (those musl has
# not: BSD's <fstab.h>, and Linux's few that programs and Linux's
# interface headers look for), DRM's
# (contrib/drm: <drm/drm.h>, ...), then the compiler's (stddef.h...).
include lib/libc/musl.mk

USER_CFLAGS := $(filter-out -ffreestanding,$(BASE_CFLAGS)) $(USER_MD_CFLAGS) \
	-nostdinc -Iinclude -I$(ABI_INC) -isystem $(LIBC_INC) -isystem lib/libc/include \
	-isystem contrib/drm -isystem $(shell $(CC) -print-file-name=include)
USER_LDS    := lib/csu/$(MACHINE)/ld.script

# The compiler's support routines (aarch64's 128-bit long double
# arithmetic, ...): GCC's libgcc, or with LLVM's tools, which come with
# none for the target, compiler-rt's builtins (contrib/compiler-rt).
# Its x86 80-bit long double routines are x86's alone.  (The SDK builds
# CRT_SRCS too.)
CRT_DIR    := contrib/compiler-rt/lib/builtins
CRT_XF     := divxc3 extendhfxf2 extendxftf2 fixxfdi fixxfti fixunsxfdi fixunsxfsi fixunsxfti \
	floatdixf floattixf floatundixf floatuntixf mulxc3 powixf2 trunctfxf2 truncxfhf2 truncxfbf2
CRT_SRCS   := $(filter-out $(if $(filter x86_64,$(MACHINE_ARCH)),,$(CRT_XF:%=$(CRT_DIR)/%.c)), \
	$(wildcard $(CRT_DIR)/*.c $(CRT_DIR)/$(MACHINE_ARCH)/*.c))
ifeq ($(CONFIG_TOOLCHAIN_LLVM),y)
CRT_OBJS   := $(patsubst %,$(O)/crt/%.o,$(CRT_SRCS))
CRT_CFLAGS := -std=c11 -O2 -ffreestanding -fno-builtin -fvisibility=hidden -fomit-frame-pointer \
	$(USER_MD_CFLAGS) -nostdinc -isystem $(shell $(CC) -print-file-name=include) -I$(CRT_DIR) -w
USER_LIBGCC := $(O)/lib/libclang_rt.builtins.a
$(O)/crt/%.c.o: %.c
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CRT_CFLAGS) -c $< -o $@
$(USER_LIBGCC): $(CRT_OBJS)
	@mkdir -p $(dir $@)
	@echo "  AR      $@"
	$(Q)rm -f $@.new && $(AR) rcs $@.new $^ && mv $@.new $@
else
USER_LIBGCC := $(if $(CONFIG_TOOLCHAIN_GCC),$(shell $(CC) -print-libgcc-file-name))
endif
USER_HDRS   := $(CONFIG_H) $(filter-out $(LIBC_INC)/inix/sys,$(LIBC_HEADERS))
$(LIBC_SO): $(USER_LIBGCC)

$(O)/user/%.c.o: %.c $(USER_HDRS) | $(MACHINE_LINK) $(LIBC_INC)/inix/sys $(ABI_INC)/inix/sys
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(USER_CFLAGS) -c $< -o $@

$(O)/user/%.S.o: %.S $(USER_HDRS) | $(MACHINE_LINK) $(LIBC_INC)/inix/sys $(ABI_INC)/inix/sys
	@mkdir -p $(dir $@)
	@echo "  AS      $<"
	$(Q)$(CC) $(USER_CFLAGS) -c $< -o $@

CRT0 := $(O)/user/lib/csu/$(MACHINE)/crt0.S.o

# Libraries.  Each is built under a temporary name so that objects
# dropped from its list do not linger in the archive.  (ar keeps
# members by file name: no two sources of a library may share one.)
LIBRARIES := libfs libpci libblk libman libkbd libtty libcrypto libssl libtls libvirtio libdrmsrv \
	libudev libseat
define user-lib
include lib/$(1)/files.mk
$$(patsubst %,$(O)/user/%.o,$$($(1)-y)): USER_CFLAGS += $$($(1)_CFLAGS)
$(O)/lib/$(1).a: $$(patsubst %,$(O)/user/%.o,$$($(1)-y))
	@mkdir -p $$(dir $$@)
	@echo "  AR      $$@"
	$(Q)$(AR) rcs $$@.new $$^ && mv $$@.new $$@
endef
$(foreach l,$(LIBRARIES),$(eval $(call user-lib,$(l))))

# Programs; optional ones are added to PROGS-y by their configuration option.
PROGS :=
PROGS-y :=
include sbin/files.mk
include bin/files.mk
include servers/files.mk
include drivers/files.mk
include tools/test/files.mk
PROGS += $(PROGS-y)

define user-prog
$(1)_DEST ?= $(1)
$(1)_ARCHIVES := $(foreach l,$($(1)_LIBS),$(O)/lib/$(l).a) $(LIBC_A)
$(patsubst %,$(O)/user/%.o,$($(1)_SRCS)): USER_CFLAGS += $$($(1)_CFLAGS)
$(O)/user/$(1)/$(notdir $(1)): $(patsubst %,$(O)/user/%.o,$($(1)_SRCS)) $(CRT0) $$($(1)_ARCHIVES) $(USER_LDS) $(USER_LIBGCC)
	@mkdir -p $$(dir $$@)
	@echo "  LD      $$@"
	$(Q)$(LD) -nostdlib -static -z noexecstack -z max-page-size=4096 -T $(USER_LDS) -o $$@ \
		$(CRT0) $(patsubst %,$(O)/user/%.o,$($(1)_SRCS)) $$($(1)_ARCHIVES) $(USER_LIBGCC)

$(DESTDIR)/$$($(1)_DEST): $(O)/user/$(1)/$(notdir $(1))
	@mkdir -p $$(dir $$@)
	@echo "  INSTALL $$($(1)_DEST)"
	$(Q)$(OBJCOPY) --strip-debug $$< $$@
INSTALLED += $(DESTDIR)/$$($(1)_DEST)
endef
INSTALLED := $(addprefix $(DESTDIR)/tests/,$(TEST_SCRIPTS) $(TEST_DATA) $(TEST_DYN)) \
	     $(addprefix $(DESTDIR)/bin/,$(BIN_SCRIPTS)) \
	     $(addprefix $(DESTDIR)/sbin/,$(SBIN_SCRIPTS))
$(foreach p,$(PROGS),$(eval $(call user-prog,$(p))))

# The shared C library, which is the dynamic linker as well: programs
# name it as /lib/ld-musl-<arch>.so.1 (PT_INTERP), a link to it.  It
# finds their libraries in the directories its .path file lists.
$(DESTDIR)/lib/libc.so: $(LIBC_SO)
	@mkdir -p $(dir $@)
	@echo "  INSTALL lib/libc.so"
	$(Q)$(OBJCOPY) --strip-debug $< $@
$(DESTDIR)/lib/$(LDSO_NAME): | $(DESTDIR)/lib/libc.so
	$(Q)ln -sfn libc.so $@
$(DESTDIR)/etc/ld-musl-$(MACHINE_ARCH).path: share/mk/inix.user.mk
	@mkdir -p $(dir $@)
	$(Q)printf '%s\n' $(LDSO_PATH) > $@
INSTALLED += $(DESTDIR)/lib/libc.so $(DESTDIR)/lib/$(LDSO_NAME) \
	     $(DESTDIR)/etc/ld-musl-$(MACHINE_ARCH).path

# Shared libraries of the base system, in /lib beside libc.so: libudev
# and libseat, which the ports link (through the SDK).  Each is one copy
# on the machine, so that a library and the program using it, or two
# libraries, never hold structures laid out by two versions of it (as
# when each port had its own static copy).  What each gives is in its
# version script (lib/NAME/NAME.map): its calls, nothing else.  Base
# programs, which are static, link the archives.
SHARED_LIBRARIES := libudev libseat
SHLIB_LDFLAGS := -shared -nostdlib -z noexecstack -z max-page-size=4096 --hash-style=both
define user-shlib
$(O)/lib/$(1).so.1: $(O)/lib/$(1).a lib/$(1)/$(1).map $(LIBC_SO) $(USER_LIBGCC)
	@echo "  LD      $$@"
	$(Q)$(LD) $(SHLIB_LDFLAGS) -soname $(1).so.1 --version-script lib/$(1)/$(1).map -o $$@ \
		--whole-archive $(O)/lib/$(1).a --no-whole-archive -L$(O)/lib -lc $(USER_LIBGCC)
$(DESTDIR)/lib/$(1).so.1: $(O)/lib/$(1).so.1
	@mkdir -p $$(dir $$@)
	@echo "  INSTALL lib/$(1).so.1"
	$(Q)$(OBJCOPY) --strip-debug $$< $$@
INSTALLED += $(DESTDIR)/lib/$(1).so.1
endef
$(foreach l,$(SHARED_LIBRARIES),$(eval $(call user-shlib,$(l))))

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

# The certificate authorities TLS trusts (fetch's https), as OpenBSD's
# /etc/ssl/cert.pem: Mozilla's, as LibreSSL comes with them.
$(DESTDIR)/etc/ssl/cert.pem: $(LIBRESSL)/cert.pem
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
INSTALLED += $(DESTDIR)/etc/ssl/cert.pem

# Keymaps (keymap(5)), in /share/keymaps.
KEYMAPS := $(wildcard share/keymaps/*)
$(DESTDIR)/share/keymaps/%: share/keymaps/%
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
INSTALLED += $(addprefix $(DESTDIR)/,$(KEYMAPS))

# Time zones by name (tzset(8), TZ=Europe/Berlin), in /share/zoneinfo:
# each a POSIX rule, the last line of tzdata's compiled file (2026f's;
# refresh with tail -n 1 /usr/share/zoneinfo/NAME).
ZONES := $(shell find share/zoneinfo -type f)
$(DESTDIR)/share/zoneinfo/%: share/zoneinfo/%
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
INSTALLED += $(addprefix $(DESTDIR)/,$(ZONES))

# The root's directories (DESTDIR is the root partition's contents).
ROOT_DIRS := boot dev home local mnt proc root srv tmp var

# The initrd: only what init needs to reach the root file system on the
# boot disk (sbin/init's boot()), and a few tools for a shell if it
# cannot: the console and the keyboard, the VFS, the initrd's own file
# system, /dev, the PCI server, the disk drivers and ext2fs; fsck.ext2
# (init checks the root), mount, sh, ls and cat, and the accounts (for
# the shell's prompt).  Everything else init starts from the root.
# (Drivers the configuration leaves out are not there to put in.)
INITRD_PROGS := sbin/init sbin/console sbin/seat sbin/i8042 sbin/vfs sbin/tarfs sbin/devfs \
	sbin/pci sbin/ahci sbin/nvme sbin/usb sbin/ext2fs sbin/fsck.ext2 sbin/mount \
	bin/sh bin/ls bin/cat etc/passwd etc/group
INITRD_DIRS := dev mnt proc srv tmp
INITRD_FILES := $(filter $(addprefix $(DESTDIR)/,$(INITRD_PROGS)),$(INSTALLED))

$(INITRD): $(INSTALLED)
	@echo "  TAR     $@"
	$(Q)mkdir -p $(addprefix $(DESTDIR)/,$(ROOT_DIRS))
	$(Q)tar --format=ustar --owner=0 --group=0 --sort=name --no-recursion \
		-C $(DESTDIR) -cf $@ $(sort $(dir $(INITRD_FILES:$(DESTDIR)/%=%)) $(INITRD_DIRS)) \
		$(INITRD_FILES:$(DESTDIR)/%=%)

.PHONY: userland
userland: $(INITRD)
all: $(INITRD)
