/*
 * The dynamic linker's entry (libc.so's): x0 = startup block, x1 = its
 * length, sp 16 byte aligned, as for any program (lib/csu/arm64/crt0.S).
 */
	.text
	.globl	_dlstart_inix
	.type	_dlstart_inix, %function
_dlstart_inix:
	mov	x29, xzr                /* mark the outermost stack frame */
	mov	x30, xzr
	bl	__inix_dlstart          /* (dlstart.c: hidden, so no relocation) */
	brk	#1

	.section .note.GNU-stack, "", %progbits
