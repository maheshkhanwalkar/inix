/*
 * Process entry point.  The kernel starts the main thread with
 *   x0 = startup block (argv, environment, file descriptors; see
 *        lib/libc/syscall/startup.h), x1 = its length, sp = 16 byte aligned.
 */
	.text
	.globl	_start
_start:
	mov	x29, xzr                /* mark the outermost stack frame */
	mov	x30, xzr
	bl	__libc_start
	brk	#1                      /* __libc_start never returns */

	.section .note.GNU-stack, "", %progbits
