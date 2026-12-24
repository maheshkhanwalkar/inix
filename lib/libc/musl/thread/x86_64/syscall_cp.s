/*
 * A system call that is a cancellation point (musl's, with the call
 * made through __syscall_dispatch_cp).  If the thread is cancelled before
 * the call, or while between __cp_begin and __cp_end (the cancellation
 * signal's handler moves it to __cp_cancel), it is cancelled now;
 * once in the call, a cancellation makes the call fail with EINTR (see
 * pthread_cancel.c), and __syscall_cp_c cancels the thread then.
 *
 *   __syscall_cp_asm(&self->cancel, nr, u, v, w, x, y, z)
 */
.text
.global __cp_begin
.hidden __cp_begin
.global __cp_end
.hidden __cp_end
.global __cp_cancel
.hidden __cp_cancel
.hidden __cancel
.global __syscall_cp_asm
.hidden __syscall_cp_asm
.type   __syscall_cp_asm,@function
__syscall_cp_asm:

__cp_begin:
	mov (%rdi),%eax
	test %eax,%eax
	jnz __cp_cancel
	mov %rsi,%rdi           /* nr */
	mov %rdx,%rsi           /* u */
	mov %rcx,%rdx           /* v */
	mov %r8,%rcx            /* w */
	mov %r9,%r8             /* x */
	mov 8(%rsp),%r9         /* y */
	mov 16(%rsp),%rax       /* z: the dispatcher's 7th argument, on the stack */
	push %rax
	call __syscall_dispatch_cp
__cp_end:
	add $8,%rsp
	ret
__cp_cancel:
	jmp __cancel
