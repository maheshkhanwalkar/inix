/*
 * arm64 kernel entry, exception vectors and the return to user mode.
 *
 * The loader enters _start at EL1 with the MMU on (its page tables: see
 * sys/arch/arm64/stand/efiboot/exec.c), interrupts masked, and x0 = the
 * struct bootinfo, through the direct map.
 *
 * Every exception saves a struct trap_frame (<machine/frame.h>) on the
 * kernel stack and calls arm64_trap(frame, kind).  From user mode, the
 * stack is the thread's own, empty: SP_EL1 is left at its top whenever
 * the thread returns to user mode, so the frame lands at td_frame.
 */
#include <machine/armreg.h>

#define TF_SIZE   304
#define TF_SP     (31 * 8)
#define TF_ELR    (32 * 8)
#define TF_SPSR   (33 * 8)
#define TF_ESR    (34 * 8)
#define TF_FAR    (35 * 8)

/* Kinds of exception, for arm64_trap. */
#define K_SYNC_EL1 0
#define K_IRQ_EL1  1
#define K_SYNC_EL0 2
#define K_IRQ_EL0  3
#define K_ERROR    4

	.section .text.entry, "ax"
	.globl	_start
_start:
	msr	daifset, #0xf
	msr	spsel, #1
	adrp	x1, boot_stack_top
	add	x1, x1, :lo12:boot_stack_top
	mov	sp, x1
	adrp	x1, exception_vectors
	add	x1, x1, :lo12:exception_vectors
	msr	vbar_el1, x1
	isb
	mov	x29, xzr
	mov	x30, xzr
	bl	kmain
1:	wfi
	b	1b

/* ---------------------------------------------------------- exceptions */

/* Save the registers: from EL0 (el = 0) or EL1, the user's or kernel's sp. */
.macro	SAVE el
	sub	sp, sp, #TF_SIZE
	stp	x0, x1, [sp, #0 * 16]
	stp	x2, x3, [sp, #1 * 16]
	stp	x4, x5, [sp, #2 * 16]
	stp	x6, x7, [sp, #3 * 16]
	stp	x8, x9, [sp, #4 * 16]
	stp	x10, x11, [sp, #5 * 16]
	stp	x12, x13, [sp, #6 * 16]
	stp	x14, x15, [sp, #7 * 16]
	stp	x16, x17, [sp, #8 * 16]
	stp	x18, x19, [sp, #9 * 16]
	stp	x20, x21, [sp, #10 * 16]
	stp	x22, x23, [sp, #11 * 16]
	stp	x24, x25, [sp, #12 * 16]
	stp	x26, x27, [sp, #13 * 16]
	stp	x28, x29, [sp, #14 * 16]
.if \el == 0
	mrs	x0, sp_el0
.else
	add	x0, sp, #TF_SIZE
.endif
	stp	x30, x0, [sp, #TF_SP - 8]
	mrs	x0, elr_el1
	mrs	x1, spsr_el1
	stp	x0, x1, [sp, #TF_ELR]
	mrs	x0, esr_el1
	mrs	x1, far_el1
	stp	x0, x1, [sp, #TF_ESR]
	mov	x29, xzr                /* (the end of backtraces) */
.endm

.macro	VECTOR el, kind
	.balign	128
	SAVE	\el
	mov	x0, sp
	mov	x1, #\kind
	bl	arm64_trap
	b	trap_return
.endm

	.text
	.balign	2048
	.globl	exception_vectors
exception_vectors:
	/* From EL1 with SP_EL0: never used. */
	VECTOR	1, K_ERROR
	VECTOR	1, K_ERROR
	VECTOR	1, K_ERROR
	VECTOR	1, K_ERROR
	/* From EL1 with SP_EL1: the kernel (interrupts only while idle). */
	VECTOR	1, K_SYNC_EL1
	VECTOR	1, K_IRQ_EL1
	VECTOR	1, K_ERROR
	VECTOR	1, K_ERROR
	/* From EL0, AArch64: user mode. */
	VECTOR	0, K_SYNC_EL0
	VECTOR	0, K_IRQ_EL0
	VECTOR	0, K_ERROR
	VECTOR	0, K_ERROR
	/* From EL0, AArch32: never used. */
	VECTOR	0, K_ERROR
	VECTOR	0, K_ERROR
	VECTOR	0, K_ERROR
	VECTOR	0, K_ERROR

/*
 * Return to whatever the frame on the stack describes.  New threads also
 * start here with a hand-made frame (see thread_trampoline).
 */
	.globl	trap_return
trap_return:
	ldp	x0, x1, [sp, #TF_ELR]
	msr	elr_el1, x0
	msr	spsr_el1, x1
	tst	x1, #PSR_M_MASK
	b.ne	1f
	ldr	x0, [sp, #TF_SP]
	msr	sp_el0, x0
1:	ldp	x2, x3, [sp, #1 * 16]
	ldp	x4, x5, [sp, #2 * 16]
	ldp	x6, x7, [sp, #3 * 16]
	ldp	x8, x9, [sp, #4 * 16]
	ldp	x10, x11, [sp, #5 * 16]
	ldp	x12, x13, [sp, #6 * 16]
	ldp	x14, x15, [sp, #7 * 16]
	ldp	x16, x17, [sp, #8 * 16]
	ldp	x18, x19, [sp, #9 * 16]
	ldp	x20, x21, [sp, #10 * 16]
	ldp	x22, x23, [sp, #11 * 16]
	ldp	x24, x25, [sp, #12 * 16]
	ldp	x26, x27, [sp, #13 * 16]
	ldp	x28, x29, [sp, #14 * 16]
	ldr	x30, [sp, #TF_SP - 8]
	ldp	x0, x1, [sp, #0 * 16]
	add	sp, sp, #TF_SIZE
	eret

/* ------------------------------------------------------ other processors */

/*
 * Where PSCI starts another CPU: at its physical address, at EL1, with
 * the MMU off, and x0 = the physical address of a struct ap_boot
 * (mp_machdep.c), which it reads with the caches off.  It turns the MMU
 * on with the identity map in TTBR0 (to go on running here) and the
 * kernel's tables in TTBR1, then jumps to the kernel's address for
 * ap_virtual.
 */
#define AP_TTBR0  0
#define AP_TTBR1  8
#define AP_TCR    16
#define AP_SCTLR  24
#define AP_VIRT   32           /* ap_virtual's kernel address */
#define AP_STACK  40
#define AP_CPU    48

	.globl	ap_entry
ap_entry:
	msr	daifset, #0xf
	ldr	x1, =MAIR_INIX
	msr	mair_el1, x1
	ldr	x1, [x0, #AP_TCR]
	msr	tcr_el1, x1
	ldr	x1, [x0, #AP_TTBR0]
	msr	ttbr0_el1, x1
	ldr	x1, [x0, #AP_TTBR1]
	msr	ttbr1_el1, x1
	mov	x1, #CPACR_FPEN
	msr	cpacr_el1, x1
	isb
	tlbi	vmalle1
	dsb	nsh
	isb
	ldr	x1, [x0, #AP_SCTLR]
	ldr	x2, [x0, #AP_VIRT]
	ldr	x3, [x0, #AP_STACK]
	ldr	x4, [x0, #AP_CPU]
	msr	sctlr_el1, x1
	isb
	br	x2
	.ltorg

	.globl	ap_virtual
ap_virtual:
	msr	spsel, #1
	mov	sp, x3
	msr	tpidr_el1, x4
	adrp	x1, exception_vectors
	add	x1, x1, :lo12:exception_vectors
	msr	vbar_el1, x1
	isb
	mov	x0, x4
	mov	x29, xzr
	mov	x30, xzr
	bl	ap_main
2:	wfi
	b	2b

	.bss
	.balign	16
boot_stack:
	.skip	16384
boot_stack_top:
