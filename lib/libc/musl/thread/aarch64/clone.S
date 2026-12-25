/*
 * __clone(func, stack, flags, arg, ptid, tls, ctid): func(arg) in a new
 * thread (musl's, with Inix's clone and thread exit; see
 * <inix/sys/clone.h>).  The thread starts with our registers, which
 * system calls keep: func and arg stay in x10 and x11.
 */
#include <inix/sys/syscall.h>

.text
.global __clone
.hidden __clone
.type   __clone,%function
__clone:
	mov	x10, x0                 /* func */
	mov	x11, x3                 /* arg */
	mov	x0, x2                  /* flags */
	and	x1, x1, #-16            /* stack */
	mov	x2, x4                  /* ptid */
	mov	x3, x6                  /* ctid */
	mov	x4, x5                  /* tls */
	mov	x8, #SYS_clone
	svc	#0
	cbz	x0, 1f
	ret
1:	mov	x29, xzr
	mov	x30, xzr
	mov	x0, x11
	blr	x10
	mov	x8, #SYS_thread_exit
	svc	#0
	brk	#1

	.section .note.GNU-stack, "", %progbits
