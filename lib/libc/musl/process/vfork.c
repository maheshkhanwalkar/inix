/* There is no vfork (nor fork): posix_spawn makes processes. */
#include <errno.h>
#include <unistd.h>

pid_t vfork(void)
{
	errno = ENOSYS;
	return -1;
}
