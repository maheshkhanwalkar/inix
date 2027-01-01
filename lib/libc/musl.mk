#
# The C library: musl (contrib/musl), with Inix's system interface under
# it (lib/libc/syscall), built into $(O)/lib/libc.a.
#
# musl makes Linux's system calls; lib/libc/arch/$(MACHINE)/syscall_arch.h
# turns each into a call of __syscall_dispatch, which does what Linux
# would with Inix's system calls and servers.  As in musl's own build, a
# file of src/<dir>/<arch>/ replaces the one of the same name in
# src/<dir>; and a file of lib/libc/musl/<dir>/ (or <dir>/<arch>/)
# replaces musl's of the same name in either, for what Inix does
# differently (threads, process creation, start-up).
#
# Its headers, the generated ones included, are installed in
# $(LIBC_INC) for the programs built with it.
#
# The same sources, position independent, and musl's dynamic linker
# (lib/libc/ldso), make $(O)/lib/libc.so, which is the dynamic linker
# too: for the programs that are dynamically linked (the base system's
# are not).
#
MUSL     := contrib/musl
MUSL_O   := $(O)/musl
LIBC_INC := $(MUSL_O)/include
LIBC_A   := $(O)/lib/libc.a

# ------------------------------------------------------------- headers

MUSL_ARCH_H := $(wildcard $(MUSL)/arch/$(MACHINE_ARCH)/bits/*.h)
MUSL_GEN_H  := $(filter-out $(patsubst $(MUSL)/arch/$(MACHINE_ARCH)/%,$(MUSL)/arch/generic/%,$(MUSL_ARCH_H)), \
		$(wildcard $(MUSL)/arch/generic/bits/*.h))
MUSL_PUB_H  := $(wildcard $(MUSL)/include/*.h $(MUSL)/include/*/*.h)
LIBC_HEADERS := $(patsubst $(MUSL)/include/%,$(LIBC_INC)/%,$(MUSL_PUB_H)) \
	$(patsubst $(MUSL)/arch/$(MACHINE_ARCH)/%,$(LIBC_INC)/%,$(MUSL_ARCH_H)) \
	$(patsubst $(MUSL)/arch/generic/%,$(LIBC_INC)/%,$(MUSL_GEN_H)) \
	$(LIBC_INC)/bits/alltypes.h $(LIBC_INC)/bits/syscall.h $(LIBC_INC)/inix/sys

$(LIBC_INC)/%.h: $(MUSL)/include/%.h
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(LIBC_INC)/bits/%.h: $(MUSL)/arch/$(MACHINE_ARCH)/bits/%.h
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(LIBC_INC)/bits/%.h: $(MUSL)/arch/generic/bits/%.h
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(LIBC_INC)/bits/alltypes.h: $(MUSL)/arch/$(MACHINE_ARCH)/bits/alltypes.h.in $(MUSL)/include/alltypes.h.in \
			     $(MUSL)/tools/mkalltypes.sed
	@mkdir -p $(dir $@)
	@echo "  GEN     $@"
	$(Q)sed -f $(MUSL)/tools/mkalltypes.sed $(MUSL)/arch/$(MACHINE_ARCH)/bits/alltypes.h.in \
		$(MUSL)/include/alltypes.h.in > $@
$(LIBC_INC)/bits/syscall.h: $(MUSL)/arch/$(MACHINE_ARCH)/bits/syscall.h.in
	@mkdir -p $(dir $@)
	@echo "  GEN     $@"
	$(Q)cp $< $@ && sed -n -e s/__NR_/SYS_/p < $< >> $@
# The kernel's interface, as <inix/sys/...>: among musl's headers, and
# on its own (ABI_INC), for Inix's sources and programs to find it in
# first with -I.  Not as a system header, so that -MMD makes objects
# depend on it: a struct of the kernel's changed must rebuild them all.
ABI_INC := $(O)/abi
$(LIBC_INC)/inix/sys $(ABI_INC)/inix/sys:
	@mkdir -p $(dir $@)
	$(Q)ln -sfn $(CURDIR)/sys/sys $@
$(MUSL_O)/internal/version.h: $(MUSL)/VERSION
	@mkdir -p $(dir $@)
	$(Q)printf '#define VERSION "%s"\n' "$$(cat $<)" > $@

# ------------------------------------------------------------- sources

# What replaces what: a source's key is its path below src/ (or
# lib/libc/musl/) without the extension and the <arch>/ (musl's name for it,
# MACHINE_ARCH: x86_64, aarch64).
musl-key = $(basename $(subst /$(MACHINE_ARCH)/,/,$(1)))

MUSL_DIRS  := $(wildcard $(MUSL)/src/*) $(MUSL)/src/malloc/mallocng
MUSL_BASE  := $(sort $(wildcard $(addsuffix /*.c,$(MUSL_DIRS))))
MUSL_ARCH  := $(sort $(wildcard $(addsuffix /$(MACHINE_ARCH)/*.[csS],$(MUSL_DIRS))))
INIX_MUSL  := $(sort $(wildcard lib/libc/musl/*/*.[csS] lib/libc/musl/*/$(MACHINE_ARCH)/*.[csS]))
INIX_KEYS  := $(foreach f,$(INIX_MUSL),$(call musl-key,$(f:lib/libc/musl/%=%)))
ARCH_KEYS  := $(foreach f,$(MUSL_ARCH),$(call musl-key,$(f:$(MUSL)/src/%=%)))
MUSL_SRCS  := $(foreach f,$(MUSL_BASE),$(if $(filter $(call musl-key,$(f:$(MUSL)/src/%=%)), \
			$(ARCH_KEYS) $(INIX_KEYS)),,$(f))) \
	      $(foreach f,$(MUSL_ARCH),$(if $(filter $(call musl-key,$(f:$(MUSL)/src/%=%)), \
			$(INIX_KEYS)),,$(f)))

# Inix's own: the system interface, and the replacements.
include lib/libc/syscall/files.mk
LIBC_SRCS := $(MUSL_SRCS) $(INIX_MUSL) $(libc-syscall-y)
LIBC_OBJS := $(patsubst %,$(MUSL_O)/obj/%.o,$(LIBC_SRCS))

# ------------------------------------------------------------- flags

# musl's own flags (from its configure), for its sources.
MUSL_CFLAGS := -std=c99 -nostdinc -ffreestanding -fexcess-precision=standard \
	-frounding-math -fno-strict-aliasing -Wa,--noexecstack -D_XOPEN_SOURCE=700 \
	-Ilib/libc/arch/$(MACHINE) -I$(MUSL)/arch/$(MACHINE_ARCH) -I$(MUSL)/arch/generic \
	-I$(MUSL_O)/internal -I$(MUSL)/src/include -I$(MUSL)/src/internal \
	-I$(LIBC_INC) -I$(MUSL)/include \
	-O2 -pipe -fomit-frame-pointer -fno-unwind-tables -fno-asynchronous-unwind-tables \
	-ffunction-sections -fdata-sections $(USER_MD_CFLAGS) \
	-Wno-pointer-to-int-cast -Werror=implicit-function-declaration -Werror=implicit-int \
	-Werror=pointer-sign -Werror=pointer-arith -Werror=int-conversion \
	-Werror=incompatible-pointer-types -MMD -MP \
	-Werror=$(if $(CC_IS_CLANG),incompatible-pointer-types-discards-qualifiers,discarded-qualifiers)
MUSL_NOSSP  := -fno-stack-protector
# (Clang has no way to keep it from turning loops into calls of memcpy...)
MUSL_MEMOPS := $(if $(CC_IS_CLANG),,-fno-tree-loop-distribute-patterns)

# Inix's sources see musl's internals too, and the Inix headers.
# (musl's headers as system headers: its warnings are not ours.  Inix's
# are not, so -MMD makes the objects depend on them.)
MUSL_INC_DIRS := $(MUSL)/src/include $(MUSL)/src/internal $(LIBC_INC) $(MUSL)/include
LIBC_INIX_CFLAGS := $(filter-out -std=c99 $(addprefix -I,$(MUSL_INC_DIRS)),$(MUSL_CFLAGS)) \
	$(addprefix -isystem ,$(MUSL_INC_DIRS)) -std=gnu11 -D_GNU_SOURCE \
	-Wall -Wextra -Wno-unused-parameter -I$(MUSL)/src -I$(O)/include -Iinclude -I$(ABI_INC) \
	-isystem lib/libc/include -isystem contrib/drm

# Copies of musl's files, changed a little, are built as musl's own,
# beside the directory they come from.
MUSL_COPIES := lib/libc/musl/network/resolvconf.c lib/libc/musl/thread/pthread_cancel.c \
	lib/libc/musl/time/__tz.c lib/libc/musl/exit/exit.c

$(MUSL_O)/obj/%.o: CFLAGS_LIBC = $(MUSL_CFLAGS)
$(MUSL_O)/obj/lib/libc/%.o: CFLAGS_LIBC = $(LIBC_INIX_CFLAGS)
$(foreach f,$(MUSL_COPIES),$(eval $(MUSL_O)/obj/$(f).o $(MUSL_O)/pic/$(f).o: \
	CFLAGS_LIBC = $(MUSL_CFLAGS) -I$(MUSL)/src/$(patsubst lib/libc/musl/%/,%,$(dir $(f)))))
$(filter %/memcpy.c.o %/memmove.c.o %/memcmp.c.o %/memset.c.o,$(LIBC_OBJS) $(LIBC_PIC_OBJS)): \
	CFLAGS_LIBC += $(MUSL_MEMOPS)
$(filter %/__libc_start_main.c.o %/__init_tls.c.o %/__stack_chk_fail.c.o \
	 %/__set_thread_area.c.o %/memset.c.o %/memcpy.c.o,$(LIBC_OBJS) $(LIBC_PIC_OBJS)): \
	CFLAGS_LIBC += $(MUSL_NOSSP)

$(MUSL_O)/obj/%.o: % $(filter-out $(LIBC_INC)/inix/sys,$(LIBC_HEADERS)) \
		   $(MUSL_O)/internal/version.h | $(LIBC_INC)/inix/sys $(ABI_INC)/inix/sys \
		   $(MACHINE_LINK)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS_LIBC) -c $< -o $@

# (The objects are named in a file: as arguments they are too long for a
# command.  make writes it before the recipe runs, so it goes where the
# objects already are.)
$(LIBC_A): $(LIBC_OBJS)
	@mkdir -p $(dir $@)
	@echo "  AR      $@"
	$(file >$(MUSL_O)/libc.objs,$^)
	$(Q)rm -f $@.new && $(AR) rcs $@.new @$(MUSL_O)/libc.objs && mv $@.new $@

-include $(LIBC_OBJS:.o=.d)

# ------------------------------------------------------------- libc.so

# The dynamic linker: musl's (a copy of dynlink.c, with the startup
# block taken), its entry for Inix (_dlstart_inix), and musl's own
# entry, whose C part that calls (its _dlstart, for Linux, is unused).
# Before it has relocated itself it calls nothing but its own: no stack
# protector.  (The program's libraries are found as
# /etc/ld-musl-<arch>.path says: LDSO_PATH.)
LIBC_SO    := $(O)/lib/libc.so
LDSO_NAME  := ld-musl-$(MACHINE_ARCH).so.1
LDSO_PATH  := /lib /local/lib
LDSO_SRCS  := $(MUSL)/ldso/dlstart.c lib/libc/ldso/dynlink.c lib/libc/ldso/dlstart.c \
	      lib/libc/ldso/$(MACHINE)/start.S
LDSO_OBJS  := $(patsubst %,$(MUSL_O)/pic/%.o,$(LDSO_SRCS))
LIBC_PIC_OBJS := $(patsubst %,$(MUSL_O)/pic/%.o,$(LIBC_SRCS)) $(LDSO_OBJS)

$(MUSL_O)/pic/%.o: CFLAGS_LIBC = $(MUSL_CFLAGS)
$(MUSL_O)/pic/lib/libc/%.o: CFLAGS_LIBC = $(LIBC_INIX_CFLAGS)
$(MUSL_O)/pic/lib/libc/ldso/dynlink.c.o: CFLAGS_LIBC = $(MUSL_CFLAGS)
$(LDSO_OBJS): CFLAGS_LIBC += $(MUSL_NOSSP)

$(MUSL_O)/pic/%.o: % $(filter-out $(LIBC_INC)/inix/sys,$(LIBC_HEADERS)) \
		   $(MUSL_O)/internal/version.h | $(LIBC_INC)/inix/sys $(ABI_INC)/inix/sys \
		   $(MACHINE_LINK)
	@mkdir -p $(dir $@)
	@echo "  CC      $< (PIC)"
	$(Q)$(CC) $(CFLAGS_LIBC) -fPIC -c $< -o $@

# Linked as musl links it: its entry the dynamic linker's, and the
# compiler's routines it uses kept its own (USER_LIBGCC, added by
# inix.user.mk).  It may have no thread-local data, which the dynamic
# linker cannot give itself (share/doc/libc.md).  Its soname is
# libc.so, so that a program linked with its path (as Zig links) needs
# it by that name, as one linked with -lc does, not by the path.
$(LIBC_SO): $(LIBC_PIC_OBJS)
	@mkdir -p $(dir $@)
	@echo "  LD      $@"
	$(file >$(MUSL_O)/libc.so.objs,$(LIBC_PIC_OBJS))
	$(Q)$(LD) -shared -nostdlib -soname libc.so -e _dlstart_inix -z noexecstack \
		-z max-page-size=4096 --gc-sections --hash-style=both --no-undefined \
		--exclude-libs=ALL --dynamic-list=$(MUSL)/dynamic.list \
		-o $@.new @$(MUSL_O)/libc.so.objs $(USER_LIBGCC)
	$(Q)if $(READELF) -lW $@.new | grep -q '^ *TLS '; then \
		echo "$@: has thread-local data (__thread)" >&2; exit 1; fi
	$(Q)mv $@.new $@

-include $(LIBC_PIC_OBJS:.o=.d)
