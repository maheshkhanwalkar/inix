/*
 * Process entry point.  The kernel starts the main thread with
 *   rdi = startup block (argv, environment, file descriptors; see
 *         lib/libc/syscall/startup.h), rsi = its length, rsp = 16 byte aligned.
 */
	.text
	.globl	_start
_start:
	xorl	%ebp, %ebp              /* mark the outermost stack frame */
	call	__libc_start
	ud2                             /* __libc_start never returns */

	.section .note.GNU-stack, "", @progbits
