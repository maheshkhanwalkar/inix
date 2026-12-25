/* arm64 machine dependent thread state. */
#ifndef _MACHINE_PROC_H_
#define _MACHINE_PROC_H_

#include <sys/types.h>

/* The user FP/SIMD registers: q0 - q31, then FPSR and FPCR. */
struct fpstate {
	__uint128_t q[32];
	uint32_t fpsr, fpcr;
	uint64_t pad;
} __aligned(16);

struct md_thread {
	uint64_t md_sp;             /* kernel stack pointer while switched out */
	uint64_t md_tpidr;          /* user thread pointer (TPIDR_EL0) */
	struct fpstate md_fpu;
};

struct md_proc {
	int unused;
};

/* fpu.S */
void fpu_save(struct fpstate *fp);
void fpu_load(const struct fpstate *fp);

#endif
