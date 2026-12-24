/* The thread pointer (%fs on amd64): Inix's call for it. */
#include <features.h>
#include <inix/sys.h>

hidden int __set_thread_area(void *p)
{
	return sys_set_tls(p);
}
