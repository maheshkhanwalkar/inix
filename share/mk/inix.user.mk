#
# User space: the C library, programs and the initrd.
#
# Programs are declared in bin/files.mk, sbin/files.mk, ... as
#
#   PROGS += sbin/init
#   sbin/init_SRCS := sbin/init/init.c
#
# and installed into $(DESTDIR) under their directory name.  The initrd
# is a ustar archive of $(DESTDIR).
#
DESTDIR := $(O)/destdir
INITRD  := $(O)/initrd.tar

# <sys/...> for user code is the kernel's sys/sys, as in BSD.
USER_SYS_LINK := $(O)/usr/include/sys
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

# The C library and its startup code.
include lib/libc/files.mk
LIBC := $(O)/lib/libc.a
CRT0 := $(O)/user/lib/csu/$(MACHINE)/crt0.S.o

# Built under a temporary name so that objects dropped from the list
# do not linger in the archive.
$(LIBC): $(patsubst %,$(O)/user/%.o,$(libc-y))
	@mkdir -p $(dir $@)
	@echo "  AR      $@"
	$(Q)$(AR) rcs $@.new $^ && mv $@.new $@

# Programs.
PROGS :=
include sbin/files.mk
-include bin/files.mk

define user-prog
$(O)/user/$(1)/$(notdir $(1)): $(patsubst %,$(O)/user/%.o,$($(1)_SRCS)) $(CRT0) $(LIBC) $(USER_LDS)
	@echo "  LD      $$@"
	$(Q)$(LD) -nostdlib -static -z noexecstack -T $(USER_LDS) -o $$@ \
		$(CRT0) $(patsubst %,$(O)/user/%.o,$($(1)_SRCS)) $(LIBC) $(USER_LIBGCC)

$(DESTDIR)/$(1): $(O)/user/$(1)/$(notdir $(1))
	@mkdir -p $$(dir $$@)
	@echo "  INSTALL $(1)"
	$(Q)$(OBJCOPY) --strip-debug $$< $$@
endef
$(foreach p,$(PROGS),$(eval $(call user-prog,$(p))))

$(INITRD): $(addprefix $(DESTDIR)/,$(PROGS))
	@echo "  TAR     $@"
	$(Q)tar --format=ustar --owner=0 --group=0 --sort=name \
		-C $(DESTDIR) -cf $@ .

.PHONY: userland
userland: $(INITRD)
all: $(INITRD)
