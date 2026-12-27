/*
 * vfork (lib/libc/syscall/vfork.c): vfork_enter makes the child's
 * context, the kernel's fork with FORK_VFORK makes the child, and
 * vfork_leave, in each, gives vfork's result.  The child runs on our
 * stack, below our caller's frame, and may write over what is there: so
 * nothing of ours is left there across the call; the return address
 * (x30) and the context (x9) are in registers, which the kernel keeps.
 */
#include <inix/sys/syscall.h>

.text
.global vfork
.type   vfork,%function
vfork:
	stp	x29, x30, [sp, #-16]!
	bl	vfork_enter
	ldp	x29, x30, [sp], #16
	cbz	x0, 1f
	mov	x9, x0                  // the context
	mov	x1, x0                  // ... whose first word gets the pid
	mov	x0, #1                  // FORK_VFORK
	mov	x8, #SYS_fork
	svc	#0
	mov	x1, x9
	b	vfork_leave
1:	mov	w0, #-1                 // (errno set)
	ret

	.section .note.GNU-stack, "", %progbits
