/* amd64 machine dependent thread state. */
#ifndef _MACHINE_PROC_H_
#define _MACHINE_PROC_H_

#include <sys/types.h>

struct md_thread {
	uint64_t md_rsp;            /* kernel stack pointer while switched out */
	uint64_t md_fsbase;         /* user TLS base */
	uint8_t md_fpu[512] __aligned(16);  /* FXSAVE image of user FPU/SSE state */
};

/* amd64 machine dependent process state. */
struct md_proc {
	uint8_t *md_iomap;          /* I/O permission bitmap bytes [lo, hi) (iomap.c) */
	unsigned md_iomap_lo, md_iomap_hi;
	uint64_t md_iomap_gen;      /* 0: no ports */
};

#endif
