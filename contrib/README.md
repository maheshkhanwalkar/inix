# Software from elsewhere

Code kept as its authors released it, under its own license. Inix's
changes to it live outside these directories, so that a new release can
replace one whole.

## musl

`contrib/musl` is [musl](https://musl.libc.org) 1.2.5 (MIT license, see
`contrib/musl/COPYRIGHT`), the C library under `lib/libc`. Its release
tarball was checked against musl's signature (key fingerprint
`8364 8929 0BB6 B70F 99FF DA05 56BC DB59 3020 450F`), and the directories
of every architecture but x86_64 and aarch64 were removed:

    for a in arm i386 loongarch64 m68k microblaze mips mips64 \
             mipsn32 or1k powerpc powerpc64 riscv32 riscv64 s390x sh x32; do
        find contrib/musl -type d -name $a -prune -exec rm -rf {} +
    done

Nothing else was changed. musl's own build files (`Makefile`,
`configure`) are kept for reference; Inix builds it with
`lib/libc/files.mk`.

## compiler-rt

`contrib/compiler-rt` is the builtins of LLVM's
[compiler-rt](https://compiler-rt.llvm.org) 22.1.8 (Apache License 2.0
with LLVM Exceptions, see `contrib/compiler-rt/LICENSE.TXT`): the
compiler's support routines, such as aarch64's 128-bit `long double`
arithmetic, for programs built with LLVM's tools, which have no copy of
them for the target (GCC brings its own, libgcc). They come from the
`llvm-project-22.1.8.src.tar.xz` release, checked against its signature
(key fingerprint `FFB3 3689 80F3 E6BB 5737 145A 316C 56D0 64CA CBA5`).
Only `lib/builtins` is kept, and of it the headers and the sources of
its generic and 128-bit float lists (`GENERIC_SOURCES` and
`GENERIC_TF_SOURCES` in its `CMakeLists.txt`), with `aarch64/fp_mode.c`
for that list's `fp_mode.c`, and without `apple_versioning.c`,
`os_version_check.c` and `trampoline_setup.c` (Apple's and PowerPC's).
For programs built for Inix as Linux (the SDK), also what that list has
for Linux (`clear_cache.c`, `atomic.c`, `gcc_personality_v0.c`; not
`emutls.c`, `enable_execute_stack.c` and `eprintf.c`, which Inix's
programs never want), and the x86 80-bit and bfloat16 lists
(`x86_80_BIT_SOURCES`, `BF16_SOURCES`). Nothing was changed;
`share/mk/inix.user.mk` and `share/mk/inix.sdk.mk` build it.

## LibreSSL

`contrib/libressl` is [LibreSSL](https://www.libressl.org) 4.4.1,
OpenBSD's TLS library: libcrypto, libssl and libtls, for `fetch`'s
HTTPS and for programs built with the SDK. Its license (see
`contrib/libressl/COPYING`) is ISC for LibreSSL's own code, and for the
code from OpenSSL the OpenSSL and SSLeay licenses: BSD-style, but with
an advertising clause, that materials advertising a product using it
acknowledge the OpenSSL Project and Eric Young. Its `cert.pem`, which
Inix installs as `/etc/ssl/cert.pem`, is OpenBSD's, of Mozilla's
certificate authorities (Mozilla Public License 2.0). The release
tarball, `libressl-4.4.1.tar.gz`, was checked against its signature (key
fingerprint `A1EB 079B 8D3E B92B 4EBD 3139 663A F51B D5E4 D8D5`) and the
published SHA256. Of it, only the C sources and headers of `crypto`,
`ssl`, `tls` and `include` are kept (none of the assembly: Inix builds
it in C alone), with `COPYING`, `VERSION`, `README.md` and `cert.pem`:

    (cd libressl-4.4.1 && find crypto ssl tls include -type f \
        \( -name '*.c' -o -name '*.h' \) -print0 |
        tar --null -cf - -T - COPYING VERSION README.md cert.pem) |
        tar -xf - -C contrib/libressl

Nothing was changed. `lib/libcrypto`, `lib/libssl` and `lib/libtls`
build it, with the sources and flags LibreSSL's CMake build chooses for
`x86_64-inix-linux-musl` and `aarch64-inix-linux-musl` (configured with
the SDK, `-DENABLE_ASM=OFF`; its `compile_commands.json`).

## DRM's interface

`contrib/drm/drm` is Linux's interface to its graphics drivers (the
Direct Rendering Manager): `drm.h`, `drm_mode.h` and `drm_fourcc.h`,
and the virtio GPU driver's own requests, `virtgpu_drm.h` (what Mesa's
virgl driver makes), and Intel's, `i915_drm.h` (Mesa's iris), from Linux 7.3's `include/uapi/drm`, as Fedora's `kernel-headers`
7.3.3 installs them in `/usr/include/drm` (MIT license, each file's own
notice).  Inix's graphics drivers speak it over IPC (see
`share/doc/drivers.md`, Section 17.9), so that programs written for
it, libdrm and Mesa, work unchanged.  The few Linux headers they include
(`<linux/types.h>`, `<asm/ioctl.h>`, ...) are Inix's own, in
`lib/libc/include`.  Nothing was changed.
