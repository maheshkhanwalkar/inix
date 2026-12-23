/* Requests for init: reboot, to end the system, and init_gui (<inix/proto.h>). */
#include <sys/reboot.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include "../gen/fd.h"

int reboot(int how)
{
	struct ipc_msg m = { .tag = INIT_REBOOT, .w = { how } };
	return __seterr(ipc_rpc(__ns_handle, &m));     /* no answer if it works */
}

int init_gui(int on)
{
	struct ipc_msg m = { .tag = INIT_GUI, .w = { on != 0 } };
	return __seterr(ipc_rpc(__ns_handle, &m));
}
