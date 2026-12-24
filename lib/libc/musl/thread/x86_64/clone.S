/*
 * __clone(func, stack, flags, arg, ptid, tls, ctid): func(arg) in a new
 * thread (musl's, with Inix's clone and thread exit; see
 * <inix/sys/clone.h>).  The thread starts with our registers on its own
 * stack: func stays in r9, arg goes on that stack.
 */
#include <inix/sys/syscall.h>

.text
.global __clone
.hidden __clone
.type   __clone,@function
__clone:
	mov %rdi,%r11
	mov %rdx,%rdi           /* flags */
	mov %r8,%rdx            /* ptid */
	mov %r9,%r8             /* tls */
	mov 8(%rsp),%r10        /* ctid */
	mov %r11,%r9            /* func */
	and $-16,%rsi
	sub $8,%rsi
	mov %rcx,(%rsi)         /* arg */
	mov $SYS_clone,%eax
	syscall
	test %eax,%eax
	jnz 1f
	xor %ebp,%ebp
	pop %rdi
	call *%r9
	mov $SYS_thread_exit,%eax
	syscall
	hlt
1:	ret

	.section .note.GNU-stack, "", @progbits
