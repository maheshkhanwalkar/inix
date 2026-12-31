#
# The SDK: what it takes to build programs for Inix with LLVM, outside
# this tree (the ports, ports/), on the host and later on Inix itself.
#
#   make sdk            $(O)/sdk
#
# Inix's C library is musl, and its system interface is reached through
# musl's Linux one, so to clang Inix is a Linux with musl: the target is
# <arch>-inix-linux-musl, and programs are position independent,
# linked by lld against libc.so (which is the dynamic linker as well,
# /lib/ld-musl-<arch>.so.1: share/doc/libc.md), or statically with
# -static, with compiler-rt's builtins and (C++) libc++, which holds
# libc++abi and libunwind as well (libc++.so.1, or with -static
# libc++.a).  The SDK is laid out as the tools are
# installed on Inix, in /local:
#
#   bin/<triple>.cfg            clang's options for the target (which a
#                               clang built for Inix reads by itself)
#   bin/<triple>-clang, ...     on the host: clang with that configuration;
#                               <triple>-ar, ... LLVM's tools
#   lib/clang/<v>/              clang's own headers, and its runtime:
#                               lib/<triple>/libclang_rt.builtins.a
#   sysroot/usr/include         musl's headers, <inix/...>, <inix/sys/...>
#                               and <machine/...>
#   sysroot/usr/lib             crt1.o and Scrt1.o (our crt0), libc.so,
#                               libc.a, and musl's empty libm.a, ...
#   include, lib, ...           the ports' (built with port.sh), libc++'s
#                               among them
#
# The host's clang and lld build with it; any LLVM of the version the
# SDK's headers came from will do.
#
SDK         := $(O)/sdk
SDK_TRIPLE  := $(MACHINE_ARCH)-inix-linux-musl
SDK_CLANG   ?= clang
SDK_AR      ?= llvm-ar
SDK_RESDIR  := $(shell $(SDK_CLANG) -print-resource-dir 2>/dev/null)
SDK_CLANGV  := $(notdir $(SDK_RESDIR))
SDK_RT      := $(SDK)/lib/clang/$(SDK_CLANGV)/lib/$(SDK_TRIPLE)
SDK_SYSROOT := $(SDK)/sysroot
SDK_TOOLS   := ar nm ranlib strip objcopy objdump readelf size strings

# The target's options.  --gcc-toolchain: no GCC (clang would find the
# host's); -mno-outline-atomics: no out-of-line atomics, which would need
# the CPU's features from compiler-rt.  libc++ is a port's (devel/libcxx),
# installed beside the ports' other libraries, in ../include and ../lib
# (which the compiler searches: the headers after the system's).
# musl's <stdc-predef.h> (__STDC_ISO_10646__: wchar_t is Unicode) is in
# every compilation, as GCC has it on Linux; clang has it only for glibc.
SDK_CFG_FLAGS := --target=$(SDK_TRIPLE) --sysroot=<CFGDIR>/../sysroot \
	--gcc-toolchain=<CFGDIR>/../sysroot/usr -D__inix__ \
	-include stdc-predef.h \
	-fuse-ld=lld --rtlib=compiler-rt --unwindlib=none -stdlib=libc++ \
	-stdlib++-isystem<CFGDIR>/../include/c++/v1 -idirafter<CFGDIR>/../include \
	-L<CFGDIR>/../lib \
	$(if $(filter aarch64,$(MACHINE_ARCH)),-mno-outline-atomics)

$(SDK)/bin/$(SDK_TRIPLE).cfg: share/mk/inix.sdk.mk $(CONFIG)
	@mkdir -p $(dir $@)
	@echo "  GEN     $@"
	$(Q){ echo "# Inix programs: musl's Linux, linked by lld, with LLVM's runtimes."; \
	      for f in $(foreach f,$(SDK_CFG_FLAGS),'$(f)'); do echo "$$f"; done; } > $@

# On the host: clang, with the SDK's configuration and its runtime (and
# none of the host's default configurations); the other tools as they are.
$(SDK)/bin/$(SDK_TRIPLE)-clang $(SDK)/bin/$(SDK_TRIPLE)-clang++: share/mk/inix.sdk.mk
	@mkdir -p $(dir $@)
	@echo "  GEN     $@"
	$(Q){ echo '#!/bin/sh'; \
	      echo '# clang for Inix, on the host (see share/mk/inix.sdk.mk).'; \
	      echo 'sdk=$$(cd "$$(dirname "$$0")/.." && pwd)'; \
	      echo 'exec $${INIX_CLANG:-$(SDK_CLANG)} --no-default-config $(if $(filter %++,$@),--driver-mode=g++) \'; \
	      echo '	--config="$$sdk/bin/$(SDK_TRIPLE).cfg" -resource-dir="$$sdk/lib/clang/$(SDK_CLANGV)" "$$@"'; \
	    } > $@ && chmod +x $@
$(SDK)/bin/$(SDK_TRIPLE)-cc: $(SDK)/bin/$(SDK_TRIPLE)-clang
	$(Q)ln -sf $(notdir $<) $@
$(SDK)/bin/$(SDK_TRIPLE)-c++: $(SDK)/bin/$(SDK_TRIPLE)-clang++
	$(Q)ln -sf $(notdir $<) $@
$(SDK)/bin/$(SDK_TRIPLE)-ld:
	@mkdir -p $(dir $@)
	$(Q)ln -sf $$(command -v ld.lld) $@
$(SDK)/bin/$(SDK_TRIPLE)-%:
	@mkdir -p $(dir $@)
	$(Q)ln -sf $$(command -v llvm-$*) $@

# Headers: musl's (with <inix/sys/...>, the kernel's), Inix's own, the
# machine's, which the kernel's include, lib/libc/include's: those musl
# has not (BSD's <fstab.h>, and Linux's that programs from there look
# for: <linux/futex.h>), DRM's (<drm/drm.h>, ...), LibreSSL's
# (<openssl/...>, <tls.h>), and our libudev's and libseat's (with its
# backends' <libseat_backend.h>).
$(SDK_SYSROOT)/usr/include/.stamp: $(LIBC_HEADERS) share/mk/inix.sdk.mk \
		$(wildcard include/inix/*.h sys/sys/*.h sys/arch/$(MACHINE)/include/*.h \
		lib/libc/include/*.h lib/libc/include/*/*.h contrib/drm/drm/*.h $(LIBRESSL)/include/openssl/*.h \
		$(LIBRESSL)/include/tls.h lib/libudev/libudev.h lib/libseat/libseat.h \
		lib/libseat/libseat_backend.h)
	@echo "  INSTALL $(SDK_SYSROOT)/usr/include"
	$(Q)rm -rf $(dir $@) && mkdir -p $(dir $@)machine
	$(Q)cp -RL $(LIBC_INC)/. $(dir $@)
	$(Q)cp include/inix/*.h $(dir $@)inix/
	$(Q)cp sys/arch/$(MACHINE)/include/*.h $(dir $@)machine/
	$(Q)cp -R lib/libc/include/. contrib/drm/. $(dir $@)
	$(Q)cp -R $(LIBRESSL)/include/openssl $(LIBRESSL)/include/tls.h $(dir $@)
	$(Q)cp lib/libudev/libudev.h lib/libseat/libseat.h lib/libseat/libseat_backend.h $(dir $@)
	$(Q)touch $@

# Libraries: libc, shared and static, our crt0 as crt1.o and Scrt1.o
# (position independent programs': it is both), with empty crti.o and
# crtn.o, as the C library runs the constructors, musl's empty archives,
# so that -lm, -lpthread, ... link, and the base system's LibreSSL
# (-ltls -lssl -lcrypto; static, but position independent), and our own
# libudev and libseat, for the ports: shared only, the base system's in
# /lib, so that no port has a copy of its own (share/mk/inix.user.mk);
# with their pkg-config files, in usr/lib/pkgconfig, which port.sh's
# pkg-config searches, and udev's, which says where udev's rules would go.
SDK_EMPTY_LIBS := m pthread rt dl util xnet crypt resolv
SDK_BASE_LIBS := crypto ssl tls
SDK_SHARED_LIBS := udev seat
SDK_PC := udev seat
SDK_LIBS := $(SDK_SYSROOT)/usr/lib/libc.a $(SDK_SYSROOT)/usr/lib/libc.so \
	$(SDK_SYSROOT)/usr/lib/crt1.o $(SDK_SYSROOT)/usr/lib/Scrt1.o \
	$(SDK_SYSROOT)/usr/lib/crti.o $(SDK_SYSROOT)/usr/lib/crtn.o \
	$(foreach l,$(SDK_EMPTY_LIBS) $(SDK_BASE_LIBS),$(SDK_SYSROOT)/usr/lib/lib$(l).a) \
	$(foreach l,$(SDK_SHARED_LIBS),$(SDK_SYSROOT)/usr/lib/lib$(l).so.1 $(SDK_SYSROOT)/usr/lib/lib$(l).so) \
	$(foreach l,$(SDK_PC),$(SDK_SYSROOT)/usr/lib/pkgconfig/lib$(l).pc) \
	$(SDK_SYSROOT)/usr/lib/pkgconfig/udev.pc
$(SDK_SYSROOT)/usr/lib/libc.a: $(LIBC_A)
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(SDK_SYSROOT)/usr/lib/libc.so: $(LIBC_SO)
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(foreach l,$(SDK_BASE_LIBS),$(SDK_SYSROOT)/usr/lib/lib$(l).a): $(SDK_SYSROOT)/usr/lib/%.a: $(O)/lib/%.a
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(foreach l,$(SDK_SHARED_LIBS),$(SDK_SYSROOT)/usr/lib/lib$(l).so.1): $(SDK_SYSROOT)/usr/lib/%: $(O)/lib/%
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(foreach l,$(SDK_SHARED_LIBS),$(SDK_SYSROOT)/usr/lib/lib$(l).so): %.so: | %.so.1
	$(Q)ln -sfn $(notdir $|) $@
$(SDK_SYSROOT)/usr/lib/pkgconfig/libudev.pc: lib/libudev/libudev.pc
$(SDK_SYSROOT)/usr/lib/pkgconfig/libseat.pc: lib/libseat/libseat.pc
$(SDK_SYSROOT)/usr/lib/pkgconfig/udev.pc: lib/libudev/udev.pc
$(foreach l,$(SDK_PC),$(SDK_SYSROOT)/usr/lib/pkgconfig/lib$(l).pc) $(SDK_SYSROOT)/usr/lib/pkgconfig/udev.pc:
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(SDK_SYSROOT)/usr/lib/crt1.o $(SDK_SYSROOT)/usr/lib/Scrt1.o: $(CRT0)
	@mkdir -p $(dir $@)
	$(Q)cp $< $@
$(SDK_SYSROOT)/usr/lib/crti.o $(SDK_SYSROOT)/usr/lib/crtn.o $(SDK_RT)/clang_rt.crtbegin.o \
		$(SDK_RT)/clang_rt.crtend.o:
	@mkdir -p $(dir $@)
	$(Q)$(SDK_CLANG) --target=$(SDK_TRIPLE) -c -x c /dev/null -o $@
$(SDK_SYSROOT)/usr/lib/lib%.a:
	@mkdir -p $(dir $@)
	$(Q)rm -f $@ && $(SDK_AR) rcs $@

# compiler-rt's builtins (contrib/compiler-rt), built by clang for the
# target whatever compiler builds Inix; position independent, for
# shared libraries as well as programs.  For Linux, as clang sees the
# target, a few want the C library's headers (clear_cache.c's assert.h).
SDK_CRT_OBJS := $(patsubst %,$(O)/sdk-crt/%.o,$(CRT_SRCS))
$(O)/sdk-crt/%.c.o: %.c | $(SDK_SYSROOT)/usr/include/.stamp
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(SDK_CLANG) --target=$(SDK_TRIPLE) -std=c11 -O2 -ffreestanding -fno-builtin \
		-fvisibility=hidden -fomit-frame-pointer -fPIC \
		$(if $(filter aarch64,$(MACHINE_ARCH)),-mno-outline-atomics) \
		-nostdinc -isystem $(SDK_RESDIR)/include -isystem $(SDK_SYSROOT)/usr/include \
		-I$(CRT_DIR) -w -c $< -o $@
$(SDK_RT)/libclang_rt.builtins.a: $(SDK_CRT_OBJS)
	@mkdir -p $(dir $@)
	@echo "  AR      $@"
	$(Q)rm -f $@ && $(SDK_AR) rcs $@ $^

# clang's headers (stddef.h, the intrinsics, ...).
$(SDK)/lib/clang/$(SDK_CLANGV)/include/.stamp: $(SDK_RESDIR)/include
	@mkdir -p $(dir $@)
	$(Q)cp -R $(SDK_RESDIR)/include/. $(dir $@)
	$(Q)touch $@

SDK_FILES := $(SDK)/bin/$(SDK_TRIPLE).cfg \
	$(foreach t,clang clang++ cc c++ ld $(SDK_TOOLS),$(SDK)/bin/$(SDK_TRIPLE)-$(t)) \
	$(SDK_SYSROOT)/usr/include/.stamp $(SDK_LIBS) \
	$(SDK)/lib/clang/$(SDK_CLANGV)/include/.stamp $(SDK_RT)/libclang_rt.builtins.a \
	$(SDK_RT)/clang_rt.crtbegin.o $(SDK_RT)/clang_rt.crtend.o

.PHONY: sdk
sdk: $(SDK_FILES)
