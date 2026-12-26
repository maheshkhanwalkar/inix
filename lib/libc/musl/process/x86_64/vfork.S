/*
 * vfork and fork (lib/libc/syscall/vfork.c): vfork_enter keeps the
 * parent's state and gives a jmp_buf, and setjmp, jumped to with our
 * caller's stack as it is, saves our caller in it and returns 0, for the
 * child; when the child execs or exits, longjmp makes this return again,
 * the child's pid.  _Fork (musl's fork without its handlers) is the same.
 */
.text
.global vfork
.global fork
.global _Fork
.type   vfork,@function
.type   fork,@function
.type   _Fork,@function
vfork:
fork:
_Fork:
	sub $8,%rsp             /* (the stack aligned for the call) */
	call vfork_enter
	add $8,%rsp
	test %rax,%rax
	jz 1f
	mov %rax,%rdi
	jmp setjmp
1:	mov $-1,%eax            /* (errno set) */
	ret

	.section .note.GNU-stack, "", @progbits
