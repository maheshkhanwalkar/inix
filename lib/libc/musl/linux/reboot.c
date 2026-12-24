/*
 * reboot: ask init to end the system (INIT_REBOOT, <inix/proto.h>),
 * which unmounts the file systems first; RB_AUTOBOOT, RB_HALT_SYSTEM or
 * RB_POWER_OFF.  Root only, and no return if it works.
 */
#include <sys/reboot.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include "../../inix/libc.h"

int reboot(int how)
{
	struct ipc_msg m = { .tag = INIT_REBOOT, .w = { (unsigned)how } };
	return __seterr(ipc_rpc(__ns_handle, &m));     /* no answer if it works */
}
