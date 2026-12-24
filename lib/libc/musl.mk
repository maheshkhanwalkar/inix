#
# The C library: musl (contrib/musl), with Inix's system interface under
# it (lib/libc/syscall), built into $(O)/lib/libc-musl.a.
#
# musl makes Linux's system calls; lib/libc/arch/$(MACHINE)/syscall_arch.h
# turns each into a call of __syscall_dispatch, which does what Linux
# would with Inix's system calls and servers.  As in musl's own build, a
# file of src/<dir>/x86_64/ replaces the one of the same name in
# src/<dir>; and a file of lib/libc/musl/<dir>/ (or <dir>/x86_64/)
# replaces musl's of the same name in either, for what Inix does
# differently (threads, process creation, start-up).
#
# Its headers, the generated ones included, are installed in
# $(LIBC_INC) for the programs built with it.
#
MUSL     := contrib/musl
MUSL_O   := $(O)/musl
LIBC_INC := $(MUSL_O)/include
LIBC_A   := $(O)/lib/libc-musl.a

# ------------------------------------------------------------- headers

MUSL_ARCH_H := $(wildcard $(MUSL)/arch/x86_64/bits/*.h)
MUSL_GEN_H  := $(filter-out $(patsubst $(MUSL)/arch/x86_64/%,$(MUSL)/arch/generic/%,$(MUSL_ARCH_H)), \
		$(wildcard $(MUSL)/arch/generic/bits/*.h))
MUSL_PUB_H  := $(wildcard $(MUSL)/include/*.h $(MUSL)/include/*/*.h)
LIBC_HEADERS := $(patsubst $(MUSL)/include/%,$(LIBC_INC)/%,$(MUSL_PUB_H)) \
	$(patsubst $(MUSL)/arch/x86_64/%,$(LIBC_INC)/%,$(MUSL_ARCH_H)) \
	$(patsubst $(MUSL)/arch/generic/%,$(LIBC_INC)/%,$(MUSL_GEN_H)) \
	$(LIBC_INC)/bits/alltypes.h $(LIBC_INC)/bits/syscall.h $(LIBC_INC)/inix/sys

$(LIBC_INC)/%.h: $(MUSL)/include/%.h
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(LIBC_INC)/bits/%.h: $(MUSL)/arch/x86_64/bits/%.h
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(LIBC_INC)/bits/%.h: $(MUSL)/arch/generic/bits/%.h
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(LIBC_INC)/bits/alltypes.h: $(MUSL)/arch/x86_64/bits/alltypes.h.in $(MUSL)/include/alltypes.h.in \
			     $(MUSL)/tools/mkalltypes.sed
	@mkdir -p $(dir $@)
	@echo "  GEN     $@"
	$(Q)sed -f $(MUSL)/tools/mkalltypes.sed $(MUSL)/arch/x86_64/bits/alltypes.h.in \
		$(MUSL)/include/alltypes.h.in > $@
$(LIBC_INC)/bits/syscall.h: $(MUSL)/arch/x86_64/bits/syscall.h.in
	@mkdir -p $(dir $@)
	@echo "  GEN     $@"
	$(Q)cp $< $@ && sed -n -e s/__NR_/SYS_/p < $< >> $@
# The kernel's interface (see USER_SYS_LINK).
$(LIBC_INC)/inix/sys:
	@mkdir -p $(dir $@)
	$(Q)ln -sfn $(CURDIR)/sys/sys $@
$(MUSL_O)/internal/version.h: $(MUSL)/VERSION
	@mkdir -p $(dir $@)
	$(Q)printf '#define VERSION "%s"\n' "$$(cat $<)" > $@

# ------------------------------------------------------------- sources

# What replaces what: a source's key is its path below src/ (or
# lib/libc/musl/) without the extension and the x86_64/.
musl-key = $(basename $(subst /x86_64/,/,$(1)))

MUSL_DIRS  := $(wildcard $(MUSL)/src/*) $(MUSL)/src/malloc/mallocng
MUSL_BASE  := $(sort $(wildcard $(addsuffix /*.c,$(MUSL_DIRS))))
MUSL_ARCH  := $(sort $(wildcard $(addsuffix /x86_64/*.[csS],$(MUSL_DIRS))))
INIX_MUSL  := $(sort $(wildcard lib/libc/musl/*/*.[csS] lib/libc/musl/*/x86_64/*.[csS]))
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
	-Ilib/libc/arch/$(MACHINE) -I$(MUSL)/arch/x86_64 -I$(MUSL)/arch/generic \
	-I$(MUSL_O)/internal -I$(MUSL)/src/include -I$(MUSL)/src/internal \
	-I$(LIBC_INC) -I$(MUSL)/include \
	-O2 -pipe -fomit-frame-pointer -fno-unwind-tables -fno-asynchronous-unwind-tables \
	-ffunction-sections -fdata-sections $(USER_MD_CFLAGS) \
	-Wno-pointer-to-int-cast -Werror=implicit-function-declaration -Werror=implicit-int \
	-Werror=pointer-sign -Werror=pointer-arith -Werror=int-conversion \
	-Werror=incompatible-pointer-types -Werror=discarded-qualifiers -MMD -MP
MUSL_NOSSP  := -fno-stack-protector
MUSL_MEMOPS := -fno-tree-loop-distribute-patterns

# Inix's sources see musl's internals too, and the Inix headers.
# (musl's headers as system headers: its warnings are not ours.)
MUSL_INC_DIRS := $(MUSL)/src/include $(MUSL)/src/internal $(LIBC_INC) $(MUSL)/include
LIBC_INIX_CFLAGS := $(filter-out -std=c99 $(addprefix -I,$(MUSL_INC_DIRS)),$(MUSL_CFLAGS)) \
	$(addprefix -isystem ,$(MUSL_INC_DIRS)) -std=gnu11 -D_GNU_SOURCE \
	-Wall -Wextra -Wno-unused-parameter -I$(MUSL)/src -I$(O)/include -idirafter include

# Copies of musl's files, changed a little, are built as musl's own,
# beside the directory they come from.
MUSL_COPIES := lib/libc/musl/network/resolvconf.c lib/libc/musl/thread/pthread_cancel.c \
	lib/libc/musl/time/__tz.c

$(MUSL_O)/obj/%.o: CFLAGS_LIBC = $(MUSL_CFLAGS)
$(MUSL_O)/obj/lib/libc/%.o: CFLAGS_LIBC = $(LIBC_INIX_CFLAGS)
$(foreach f,$(MUSL_COPIES),$(eval $(MUSL_O)/obj/$(f).o: CFLAGS_LIBC = $(MUSL_CFLAGS) \
	-I$(MUSL)/src/$(patsubst lib/libc/musl/%/,%,$(dir $(f)))))
$(filter %/memcpy.c.o %/memmove.c.o %/memcmp.c.o %/memset.c.o,$(LIBC_OBJS)): \
	CFLAGS_LIBC += $(MUSL_MEMOPS)
$(filter %/__libc_start_main.c.o %/__init_tls.c.o %/__stack_chk_fail.c.o \
	 %/__set_thread_area.c.o %/memset.c.o %/memcpy.c.o,$(LIBC_OBJS)): \
	CFLAGS_LIBC += $(MUSL_NOSSP)

$(MUSL_O)/obj/%.o: % $(filter-out $(LIBC_INC)/inix/sys,$(LIBC_HEADERS)) \
		   $(MUSL_O)/internal/version.h | $(LIBC_INC)/inix/sys $(MACHINE_LINK)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CFLAGS_LIBC) -c $< -o $@

$(LIBC_A): $(LIBC_OBJS)
	@mkdir -p $(dir $@)
	@echo "  AR      $@"
	$(Q)rm -f $@.new && $(AR) rcs $@.new $^ && mv $@.new $@

-include $(LIBC_OBJS:.o=.d)

# ------------------------------------------------------------- programs

# Programs built with it: its headers, then the compiler's (stddef.h...),
# then Inix's for <inix/...>.
LIBC_USER_CFLAGS := $(filter-out -ffreestanding,$(BASE_CFLAGS)) $(USER_MD_CFLAGS) \
	-nostdinc -isystem $(LIBC_INC) -isystem $(shell $(CC) -print-file-name=include) \
	-idirafter include -Icommon

$(O)/muser/%.c.o: %.c $(CONFIG_H) $(filter-out $(LIBC_INC)/inix/sys,$(LIBC_HEADERS)) \
		  | $(MACHINE_LINK) $(LIBC_INC)/inix/sys
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(LIBC_USER_CFLAGS) -c $< -o $@
