/* reboot: ask init to end the system (see INIT_REBOOT in <inix/proto.h>). */
#include <sys/reboot.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include "../gen/fd.h"

int reboot(int how)
{
	struct ipc_msg m = { .tag = INIT_REBOOT, .w = { how } };
	long r = ipc_call(__ns_handle, &m);     /* no answer if it works */
	return __seterr(r < 0 ? r : (long)m.w[0]);
}
