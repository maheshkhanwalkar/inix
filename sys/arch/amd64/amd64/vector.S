/*
 * Interrupt and exception entry.
 *
 * Every vector gets a 16-byte stub that pushes a uniform (error code,
 * vector) pair and jumps to isr_common, which saves the general purpose
 * registers to complete a struct trap_frame and calls trap_dispatch().
 */
#include <machine/segments.h>

#define TF_VECTOR 120  /* offsetof(struct trap_frame, vector) */
#define TF_CS 144      /* offsetof(struct trap_frame, cs) */
#define CPU_SCRATCH      8
#define CPU_KERNEL_STACK 16
#define VEC_SYSCALL 0x100

	.text
	.balign	16
	.globl	isr_stubs
isr_stubs:
	.set	vec, 0
	.rept	256
	.balign	16
	/* The CPU pushes an error code only for these exceptions. */
	.if !((vec == 8) || (vec >= 10 && vec <= 14) || (vec == 17) || (vec == 21) || (vec == 29) || (vec == 30))
	pushq	$0
	.endif
	pushq	$vec
	jmp	isr_common
	.set	vec, vec + 1
	.endr

isr_common:
	pushq	%rax
	pushq	%rbx
	pushq	%rcx
	pushq	%rdx
	pushq	%rsi
	pushq	%rdi
	pushq	%rbp
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15

	/* Clear DF and AC (user mode may have set AC to defeat SMAP). */
	pushq	$2
	popfq

	testb	$3, TF_CS(%rsp)
	jz	1f
	swapgs
1:	movq	%rsp, %rdi
	call	trap_dispatch

/*
 * Return to whatever the frame on the stack describes.  New threads also
 * start here with a hand-made frame.
 */
	.globl	trap_return
trap_return:
	testb	$3, TF_CS(%rsp)
	jz	2f
	swapgs
2:	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rbp
	popq	%rdi
	popq	%rsi
	popq	%rdx
	popq	%rcx
	popq	%rbx
	popq	%rax
	addq	$16, %rsp       /* vector and error code */
	iretq

/*
 * System call entry (the syscall instruction, MSR_LSTAR).
 *
 * The CPU leaves the user rip in rcx and rflags in r11 and does not
 * switch stacks, so build the same struct trap_frame an interrupt would
 * by hand.  The return path uses sysretq, which is considerably faster
 * than iretq.  Interrupts stay disabled throughout (MSR_SFMASK clears IF).
 */
	.globl	syscall_entry
syscall_entry:
	swapgs
	movq	%rsp, %gs:CPU_SCRATCH
	movq	%gs:CPU_KERNEL_STACK, %rsp
	pushq	$(GDT_USER_DATA | 3)    /* ss */
	pushq	%gs:CPU_SCRATCH         /* rsp */
	pushq	%r11                    /* rflags */
	pushq	$(GDT_USER_CODE | 3)    /* cs */
	pushq	%rcx                    /* rip */
	pushq	$0                      /* error code */
	pushq	$VEC_SYSCALL
	pushq	%rax
	pushq	%rbx
	pushq	%rcx
	pushq	%rdx
	pushq	%rsi
	pushq	%rdi
	pushq	%rbp
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	movq	%rsp, %rdi
	call	syscall_entry_c
	cmpq	$VEC_SYSCALL, TF_VECTOR(%rsp)
	jne	trap_return             /* the kernel rewrote the frame */

	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rbp
	popq	%rdi
	popq	%rsi
	popq	%rdx
	popq	%rcx
	popq	%rbx
	popq	%rax
	addq	$16, %rsp               /* vector, error code */
	popq	%rcx                    /* rip, for sysret */
	addq	$8, %rsp                /* cs */
	popq	%r11                    /* rflags, for sysret */
	popq	%rsp                    /* user stack; ss is implied */
	swapgs
	sysretq

	.section .note.GNU-stack, "", @progbits
