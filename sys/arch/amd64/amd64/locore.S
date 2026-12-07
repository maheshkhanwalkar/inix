/* Kernel entry from the bootloader: rdi = struct bootinfo * (direct map). */
	.section .text.entry, "ax"
	.globl	_start
_start:
	leaq	boot_stack_top(%rip), %rsp
	xorl	%ebp, %ebp
	call	kmain
1:	cli
	hlt
	jmp	1b

	.bss
	.balign	16
boot_stack:
	.skip	16384
boot_stack_top:

	.section .note.GNU-stack, "", @progbits
