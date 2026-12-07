/*
 * Thread context switch.
 *
 * void cpu_switchto(uint64_t *old_rsp, uint64_t new_rsp)
 *
 * Saves the callee-saved registers on the current kernel stack, stores
 * the stack pointer and resumes the other thread from its saved stack.
 * Everything else (caller-saved registers) is preserved by the C calling
 * convention around the call.
 */
	.text
	.globl	cpu_switchto
cpu_switchto:
	pushq	%rbp
	pushq	%rbx
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	movq	%rsp, (%rdi)
	movq	%rsi, %rsp
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbx
	popq	%rbp
	ret

/*
 * New threads are "returned to" here by cpu_switchto (see
 * cpu_thread_init).  The stack pointer then points at the thread's trap
 * frame; thread_start() runs kernel threads or releases the kernel lock
 * for user threads, which then enter user mode through trap_return.
 */
	.globl	thread_trampoline
thread_trampoline:
	call	thread_start
	jmp	trap_return

	.section .note.GNU-stack, "", @progbits
