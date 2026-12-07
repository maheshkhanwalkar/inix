/* Threads (see <inix/thread.h>). */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <inix/sys.h>
#include <inix/thread.h>

#define DEFAULT_STACK (64 * 1024)

/* Where fn returns to. */
static void thread_return(void)
{
	sys_thread_exit();
}

long thread_create(void (*fn)(void *), void *arg, size_t stack_size)
{
	if (!stack_size)
		stack_size = DEFAULT_STACK;
	char *stack = malloc(stack_size);
	if (!stack)
		return -ENOMEM;

	/*
	 * Make it look as if fn had been called: a return address on a
	 * 16 byte aligned stack, as the ABI requires at function entry.
	 */
	uintptr_t *sp = (uintptr_t *)(((uintptr_t)stack + stack_size) & ~(uintptr_t)15);
	*--sp = (uintptr_t)thread_return;
	long r = sys_thread_create(fn, sp, arg);
	if (r < 0)
		free(stack);
	return r;
}
