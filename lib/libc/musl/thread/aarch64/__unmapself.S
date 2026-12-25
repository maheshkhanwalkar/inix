/*
 * __unmapself(base, size): free a detached thread's stack, which it is
 * running on, and end the thread (musl's, with Inix's calls).
 */
#include <inix/sys/syscall.h>

.text
.global __unmapself
.type   __unmapself,%function
__unmapself:
	mov	x8, #SYS_vm_free
	svc	#0
	mov	x8, #SYS_thread_exit
	svc	#0
	brk	#1

	.section .note.GNU-stack, "", %progbits
