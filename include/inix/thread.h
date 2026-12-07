/* Threads (Inix specific; there is no pthreads). */
#ifndef _INIX_THREAD_H_
#define _INIX_THREAD_H_

#include <stddef.h>

/*
 * Run fn(arg) in a new thread of this process with a stack of the given
 * size (0: a default).  The thread ends when fn returns.  Returns the
 * thread id or a negative errno.  The stack is not freed.
 */
long thread_create(void (*fn)(void *), void *arg, size_t stack_size);

#endif
