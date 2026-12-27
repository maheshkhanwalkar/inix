/*
 * vfork (lib/libc/syscall/vfork.c): vfork_enter makes the child's
 * context, the kernel's fork with FORK_VFORK makes the child, and
 * vfork_leave, in each, gives vfork's result.  The child runs on our
 * stack, below our caller's frame, and may write over what is there: so
 * our return address is kept in a register (the kernel keeps every
 * register but rax, rcx and r11), as is the context, and put back.
 */
#include <inix/sys/syscall.h>

.text
.global vfork
.type   vfork,@function
vfork:
	sub $8,%rsp             /* (the stack aligned for the call) */
	call vfork_enter
	add $8,%rsp
	test %rax,%rax
	jz 1f
	pop %rdx                /* our return address */
	mov %rax,%r8            /* the context */
	mov %rax,%rsi           /* ... whose first word gets the pid */
	mov $1,%edi             /* FORK_VFORK */
	mov $SYS_fork,%eax
	syscall
	push %rdx
	mov %rax,%rdi
	mov %r8,%rsi
	jmp vfork_leave
1:	mov $-1,%eax            /* (errno set) */
	ret

	.section .note.GNU-stack, "", @progbits
