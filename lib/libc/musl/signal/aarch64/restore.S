/*
 * The restorer: signal handlers return here (x30), and sigreturn resumes
 * the interrupted code from the frame (musl's, with Inix's sigreturn).
 */
#include <inix/sys/syscall.h>

.text
.global __restore_rt
.hidden __restore_rt
.type __restore_rt,%function
.global __restore
.hidden __restore
.type __restore,%function
__restore:
__restore_rt:
	mov	x8, #SYS_sigreturn
	svc	#0
	brk	#1

	.section .note.GNU-stack, "", %progbits
