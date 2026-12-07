/*
 * UEFI entry point for x86_64.
 *
 * The loader is linked as a position independent ELF shared object and
 * converted to PE/COFF.  The firmware may load it anywhere, so before any
 * C code that touches absolute pointers runs, we apply our own ELF
 * R_X86_64_RELATIVE relocations (efi_relocate).
 *
 * Firmware calls us with the Microsoft x64 ABI: rcx = image handle,
 * rdx = system table.  efi_relocate and efi_main are also ms_abi so that
 * callee-saved registers are preserved for the firmware.
 */
	.text
	.globl	_start
_start:
	subq	$40, %rsp               /* 32 bytes shadow space + realign */
	movq	%rcx, 48(%rsp)          /* stash args in our own home space */
	movq	%rdx, 56(%rsp)
	leaq	ImageBase(%rip), %rcx
	leaq	_DYNAMIC(%rip), %rdx
	call	efi_relocate
	movq	48(%rsp), %rcx
	movq	56(%rsp), %rdx
	call	efi_main
	addq	$40, %rsp
	ret

/*
 * A PE image without a .reloc section is treated as "relocations
 * stripped" and could only be loaded at its preferred base.  Provide a
 * dummy (no-op) base relocation block, exactly like gnu-efi does.
 */
	.data
dummy:	.long	0

	.section .reloc, "a"
label1:
	.long	dummy - label1          /* page RVA */
	.long	12                      /* block size */
	.word	0                       /* IMAGE_REL_BASED_ABSOLUTE: no-op */
	.word	0

	.section .note.GNU-stack, "", @progbits
