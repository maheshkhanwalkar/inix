/*
 * The restorer: signal handlers return here (see <machine/signal.h>),
 * and sigreturn resumes the interrupted code.  It never returns.
 */
#include <sys/syscall.h>

	.text
	.globl	__sigreturn
	.type	__sigreturn, @function
__sigreturn:
	movl	$SYS_sigreturn, %eax
	syscall
	ud2

	.section .note.GNU-stack, "", @progbits
