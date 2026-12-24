/* Requests for init: init_gui (<inix/proto.h>; reboot is in lib/libc/musl/linux). */
#include <inix/ipc.h>
#include <inix/proto.h>
#include "libc.h"

int init_gui(int on)
{
	struct ipc_msg m = { .tag = INIT_GUI, .w = { on != 0 } };
	return __seterr(ipc_rpc(__ns_handle, &m));
}
