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
