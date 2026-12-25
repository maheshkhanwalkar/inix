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
.type   __syscall_cp_asm,%function
__syscall_cp_asm:

__cp_begin:
	ldr	w8, [x0]
	cbnz	w8, __cp_cancel
	mov	x0, x1                  // nr
	mov	x1, x2                  // u
	mov	x2, x3                  // v
	mov	x3, x4                  // w
	mov	x4, x5                  // x
	mov	x5, x6                  // y
	mov	x6, x7                  // z
	b	__syscall_dispatch_cp   // (returns to our caller)
__cp_end:
__cp_cancel:
	b	__cancel
