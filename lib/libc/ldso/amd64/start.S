/*
 * The dynamic linker's entry (libc.so's): rdi = startup block, rsi = its
 * length, rsp 16 byte aligned, as for any program (lib/csu/amd64/crt0.S).
 */
	.text
	.globl	_dlstart_inix
	.type	_dlstart_inix, @function
_dlstart_inix:
	xorl	%ebp, %ebp              /* mark the outermost stack frame */
	call	__inix_dlstart          /* (dlstart.c: hidden, so no relocation) */
	ud2

	.section .note.GNU-stack, "", @progbits
