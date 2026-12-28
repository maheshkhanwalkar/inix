/*
 * Process entry point, started one of two ways:
 *
 *  - by the kernel: rdi = startup block (argv, environment, file
 *    descriptors; see lib/libc/syscall/startup.h), never NULL, rsi =
 *    its length (0 for init: none), rsp = 16 byte aligned.
 *    __libc_start makes it what musl wants;
 *  - by the dynamic linker (libc.so: a program that names it), as on
 *    Linux: rsp -> argc, argv..., 0, envp..., 0, auxv; and rdi = 0.
 *    It has done what the startup block says already.
 */
	.text
	.globl	_start
_start:
	xorl	%ebp, %ebp              /* mark the outermost stack frame */
	testq	%rdi, %rdi
	jz	1f
	movq	main@GOTPCREL(%rip), %rdx
	call	__libc_start@PLT        /* (block, length, main) */
	ud2                             /* __libc_start never returns */
1:	movq	main@GOTPCREL(%rip), %rdi
	movl	(%rsp), %esi            /* argc */
	leaq	8(%rsp), %rdx           /* argv */
	andq	$-16, %rsp              /* (as Linux's, aligned only to 8 maybe) */
	xorl	%ecx, %ecx
	xorl	%r8d, %r8d
	xorl	%r9d, %r9d
	call	__libc_start_main@PLT   /* (main, argc, argv, 0, 0, 0) */
	ud2

	.section .note.GNU-stack, "", @progbits
