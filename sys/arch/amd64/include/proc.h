/* amd64 machine dependent thread state. */
#ifndef _MACHINE_PROC_H_
#define _MACHINE_PROC_H_

#include <sys/types.h>

struct md_thread {
	uint64_t md_rsp;            /* kernel stack pointer while switched out */
	uint64_t md_fsbase;         /* user TLS base */
	uint8_t md_fpu[512] __aligned(16);  /* FXSAVE image of user FPU/SSE state */
};

#endif
