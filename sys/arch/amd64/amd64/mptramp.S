/*
 * Application processor startup trampoline.
 *
 * The boot CPU copies this code to a page below 1 MiB and sends the AP a
 * STARTUP IPI pointing at it.  The AP begins in 16-bit real mode with
 * CS = page >> 4, IP = 0, so everything up to protected mode is addressed
 * relative to the page.  It then switches to 32-bit protected mode,
 * enables PAE paging with a temporary PML4 (which must live below 4 GiB
 * because CR3 is loaded in 32-bit mode), enters long mode and jumps to
 * ap_entry64 in the kernel proper.
 *
 * The boot CPU patches tr_gdt_base, tr_pm_entry and tr_cr3 before use.
 */
#define CR0_PE   0x00000001
#define CR0_WP   0x00010000
#define CR0_PG   0x80000000
#define CR4_PAE  0x00000020
#define MSR_EFER 0xc0000080
#define EFER_LME_NXE_SCE 0x00000901

	.text
	.code16
	.globl	mptramp_start, mptramp_end
	.globl	tr_gdt_base, tr_pm_entry, tr_cr3
mptramp_start:
	cli
	cld
	movw	%cs, %ax
	movw	%ax, %ds
	/* Our linear address is CS * 16; keep it in %ebx for later. */
	xorl	%ebx, %ebx
	movw	%ax, %bx
	shll	$4, %ebx
	lgdtl	tr_gdtr - mptramp_start
	movl	%cr0, %eax
	orl	$CR0_PE, %eax
	movl	%eax, %cr0
	ljmpl	*(tr_pm_entry - mptramp_start)

	.code32
tr_protected:
	movw	$0x10, %ax
	movw	%ax, %ds
	movw	%ax, %es
	movw	%ax, %ss
	/* A small stack at the end of the trampoline page. */
	leal	4096(%ebx), %esp

	movl	%cr4, %eax
	orl	$CR4_PAE, %eax
	movl	%eax, %cr4
	movl	(tr_cr3 - mptramp_start)(%ebx), %eax
	movl	%eax, %cr3
	movl	$MSR_EFER, %ecx
	rdmsr
	orl	$EFER_LME_NXE_SCE, %eax
	wrmsr
	movl	%cr0, %eax
	orl	$(CR0_PG | CR0_WP), %eax
	movl	%eax, %cr0

	/* Far return into the 64-bit code segment. */
	leal	(tr_long - mptramp_start)(%ebx), %eax
	pushl	$0x18
	pushl	%eax
	lret

	.code64
tr_long:
	movabsq	$ap_entry64, %rax
	jmp	*%rax

	.balign	8
tr_gdt:
	.quad	0
	.quad	0x00cf9a000000ffff      /* 0x08: 32-bit code */
	.quad	0x00cf92000000ffff      /* 0x10: 32-bit data */
	.quad	0x00af9a000000ffff      /* 0x18: 64-bit code */
tr_gdtr:
	.word	tr_gdtr - tr_gdt - 1
tr_gdt_base:
	.long	0                       /* patched: linear address of tr_gdt */
tr_pm_entry:
	.long	0                       /* patched: linear address of tr_protected */
	.word	0x08
tr_cr3:
	.long	0                       /* patched: temporary PML4 */
mptramp_end:

	.globl	tr_gdt_offset, tr_protected_offset
	.set	tr_gdt_offset, tr_gdt - mptramp_start
	.set	tr_protected_offset, tr_protected - mptramp_start

/*
 * Application processors arrive here from the trampoline above in
 * long mode on the temporary page tables.  Switch to the kernel's page
 * tables and stack and continue in C.
 */
	.text
	.code64
	.globl	ap_entry64
ap_entry64:
	movq	ap_boot_cr3(%rip), %rax
	movq	%rax, %cr3
	movq	ap_boot_stack(%rip), %rsp
	movq	ap_boot_cpu(%rip), %rdi
	xorl	%ebp, %ebp
	call	ap_main
2:	cli
	hlt
	jmp	2b

	.section .note.GNU-stack, "", @progbits
