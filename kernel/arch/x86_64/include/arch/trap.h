/* Interrupt/exception/syscall register frame for x86_64. */
#ifndef ARCH_TRAP_H
#define ARCH_TRAP_H

#include <kernel/types.h>

/*
 * Pushed on the kernel stack on every entry from interrupts, exceptions
 * and system calls (see isr.S and syscall.S).  The layout must match the
 * assembly exactly.
 */
struct trap_frame {
	uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
	uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
	uint64_t vector;
	uint64_t error;
	/* Pushed by the CPU. */
	uint64_t rip, cs, rflags, rsp, ss;
};

/* Exception vectors. */
#define VEC_DIVIDE        0
#define VEC_DEBUG         1
#define VEC_NMI           2
#define VEC_BREAKPOINT    3
#define VEC_INVALID_OP    6
#define VEC_NO_FPU        7
#define VEC_DOUBLE_FAULT  8
#define VEC_GP            13
#define VEC_PAGE_FAULT    14
#define VEC_MACHINE_CHECK 18

/* Hardware interrupts start right after the exceptions. */
#define VEC_IRQ_BASE      32
#define VEC_SPURIOUS      0xff

static inline bool trap_from_user(const struct trap_frame *f)
{
	return (f->cs & 3) != 0;
}

void trap_dispatch(struct trap_frame *f);
void dump_trap_frame(const struct trap_frame *f);

#endif
