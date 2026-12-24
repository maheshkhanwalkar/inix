/*
 * __unmapself(base, size): free a detached thread's stack, which it is
 * running on, and end the thread (musl's, with Inix's calls).
 */
#include <inix/sys/syscall.h>

.text
.global __unmapself
.type   __unmapself,@function
__unmapself:
	mov $SYS_vm_free,%eax
	syscall
	mov $SYS_thread_exit,%eax
	syscall
	hlt

	.section .note.GNU-stack, "", @progbits
