/* Random bytes from the kernel (SYS_getrandom). */
#include <unistd.h>
#include <inix/sys.h>
#include "../gen/fd.h"

int getentropy(void *buf, size_t len)
{
	long r = sys_getrandom(buf, len);
	return r < 0 ? __seterr(r) : 0;
}
