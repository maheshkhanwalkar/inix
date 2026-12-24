/*
 * The restorer: signal handlers return here, and sigreturn resumes the
 * interrupted code from the frame (musl's, with Inix's sigreturn).
 */
#include <inix/sys/syscall.h>

.text
.global __restore_rt
.hidden __restore_rt
.type __restore_rt,@function
.global __restore
.hidden __restore
.type __restore,@function
__restore:
__restore_rt:
	mov $SYS_sigreturn,%eax
	syscall
	hlt

	.section .note.GNU-stack, "", @progbits
