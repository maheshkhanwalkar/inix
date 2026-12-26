/*
 * vfork and fork (lib/libc/syscall/vfork.c): vfork_enter keeps the
 * parent's state and gives a jmp_buf, and setjmp, jumped to with our
 * caller's stack and return address as they are, saves our caller in it
 * and returns 0, for the child; when the child execs or exits, longjmp
 * makes this return again, the child's pid.  _Fork (musl's fork without
 * its handlers) is the same.
 */
.text
.global vfork
.global fork
.global _Fork
.type   vfork,%function
.type   fork,%function
.type   _Fork,%function
vfork:
fork:
_Fork:
	stp	x29, x30, [sp, #-16]!
	bl	vfork_enter
	ldp	x29, x30, [sp], #16
	cbz	x0, 1f
	b	setjmp
1:	mov	w0, #-1                 // (errno set)
	ret

	.section .note.GNU-stack, "", %progbits
