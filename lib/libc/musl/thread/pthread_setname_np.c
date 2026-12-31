/*
 * A thread's name, the kernel's (lib/libc/syscall/proc.c): musl's
 * writes /proc/self/task/<tid>/comm, which Inix has not.  At most 15
 * characters (ERANGE), as on Linux.  (SpiderMonkey's threads count on
 * naming themselves; PipeWire's and GLib's try.)
 */
#include <stdbool.h>
#include <string.h>
#include "pthread_impl.h"

int __inix_thread_name(int tid, char *name, bool set);

int pthread_setname_np(pthread_t thread, const char *name)
{
	if (strnlen(name, 16) > 15)
		return ERANGE;
	return __inix_thread_name(thread->tid, (char *)name, true);
}
