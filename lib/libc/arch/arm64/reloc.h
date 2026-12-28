/* musl's arch/aarch64/reloc.h, but for CRTJMP (lib/libc/ldso). */
#if __BYTE_ORDER == __BIG_ENDIAN
#define ENDIAN_SUFFIX "_be"
#else
#define ENDIAN_SUFFIX ""
#endif

#define LDSO_ARCH "aarch64" ENDIAN_SUFFIX

#define NO_LEGACY_INITFINI

#define TPOFF_K 0

#define REL_SYMBOLIC    R_AARCH64_ABS64
#define REL_GOT         R_AARCH64_GLOB_DAT
#define REL_PLT         R_AARCH64_JUMP_SLOT
#define REL_RELATIVE    R_AARCH64_RELATIVE
#define REL_COPY        R_AARCH64_COPY
#define REL_DTPMOD      R_AARCH64_TLS_DTPMOD64
#define REL_DTPOFF      R_AARCH64_TLS_DTPREL64
#define REL_TPOFF       R_AARCH64_TLS_TPREL64
#define REL_TLSDESC     R_AARCH64_TLSDESC

/* (Inix: the program's crt0 tells this start from the kernel's by x0 = 0.) */
#define CRTJMP(pc,sp) do { \
	register size_t __pc __asm__("x16") = (size_t)(pc); \
	__asm__ __volatile__( "mov sp,%1 ; mov x0,xzr ; br %0" \
		: : "r"(__pc), "r"(sp) : "memory" ); \
} while (0)
