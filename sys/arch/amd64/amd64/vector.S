/*
 * Interrupt and exception entry.
 *
 * Every vector gets a 16-byte stub that pushes a uniform (error code,
 * vector) pair and jumps to isr_common, which saves the general purpose
 * registers to complete a struct trap_frame and calls trap_dispatch().
 */
#include <machine/segments.h>

#define TF_CS 144      /* offsetof(struct trap_frame, cs) */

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

	.section .note.GNU-stack, "", @progbits
