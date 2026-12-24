/*
 * reboot: ask init to end the system (INIT_REBOOT, <inix/proto.h>),
 * which unmounts the file systems first; RB_AUTOBOOT, RB_HALT_SYSTEM or
 * RB_POWER_OFF.  Root only, and no return if it works.
 */
#include <sys/reboot.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "../../inix/libc.h"

int reboot(int how)
{
	int init = ns_lookup("init", 0);
	if (init < 0)
		return __seterr(init);
	struct ipc_msg m = { .tag = INIT_REBOOT, .w = { (unsigned)how } };
	long r = ipc_rpc(init, &m);             /* no answer if it works */
	sys_handle_close(init);
	return __seterr(r);
}
