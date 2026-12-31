/* A thread's name, the kernel's: see pthread_setname_np.c. */
#include <stdbool.h>
#include <string.h>
#include "pthread_impl.h"

int __inix_thread_name(int tid, char *name, bool set);

int pthread_getname_np(pthread_t thread, char *name, size_t len)
{
	char buf[16];

	if (len < sizeof(buf))
		return ERANGE;
	int err = __inix_thread_name(thread->tid, buf, false);
	if (!err)
		memcpy(name, buf, sizeof(buf));
	return err;
}
