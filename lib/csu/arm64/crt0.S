/*
 * Process entry point, started one of two ways:
 *
 *  - by the kernel: x0 = startup block (argv, environment, file
 *    descriptors; see lib/libc/syscall/startup.h), never NULL, x1 =
 *    its length (0 for init: none), sp = 16 byte aligned.
 *    __libc_start makes it what musl wants;
 *  - by the dynamic linker (libc.so: a program that names it), as on
 *    Linux: sp -> argc, argv..., 0, envp..., 0, auxv; and x0 = 0.
 *    It has done what the startup block says already.
 */
	.text
	.globl	_start
_start:
	mov	x29, xzr                /* mark the outermost stack frame */
	mov	x30, xzr
	cbz	x0, 1f
	adrp	x2, :got:main
	ldr	x2, [x2, :got_lo12:main]
	bl	__libc_start            /* (block, length, main) */
	brk	#1                      /* __libc_start never returns */
1:	adrp	x0, :got:main
	ldr	x0, [x0, :got_lo12:main]
	mov	x6, sp
	ldr	w1, [x6]                /* argc */
	add	x2, x6, #8              /* argv */
	and	sp, x6, #-16            /* (as Linux's, aligned only to 8 maybe) */
	mov	x3, xzr
	mov	x4, xzr
	mov	x5, xzr
	bl	__libc_start_main       /* (main, argc, argv, 0, 0, 0) */
	brk	#1

	.section .note.GNU-stack, "", %progbits
