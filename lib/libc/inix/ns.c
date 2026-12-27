/*
 * The name service and starting servers (see <inix/server.h>).  Names
 * are asked of our namespace, which passes them on to its /srv.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "libc.h"

#define SLOW_START      10      /* seconds before spawn_server says it waits */
#define LOST_WAIT       100000000ull    /* ns_service_lost: each wait (ns) */
#define LOST_TRIES      50              /* ... and how many */

int ns_lookup(const char *name, bool wait)
{
	if (!__ns_handle)
		return -ENOENT;
	struct ipc_msg m = { .tag = NS_LOOKUP, .w = { wait }, .sbuf = name, .slen = strlen(name) };
	long r = ipc_rpc(__ns_handle, &m);
	return r < 0 ? r : (int)m.w[3];
}

int ns_service(int *cache, const char *name, bool wait)
{
	int h = __atomic_load_n(cache, __ATOMIC_ACQUIRE);
	if (h > 0)
		return h;
	if ((h = ns_lookup(name, wait)) < 0)
		return h;
	int none = 0;
	if (!__atomic_compare_exchange_n(cache, &none, h, false, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE)) {
		sys_handle_close(h);    /* another thread was first */
		return none;
	}
	return h;
}

/*
 * The dead handle is not closed: another thread may be about to use it,
 * and its number, given to something else, would take that thread's
 * call there.  Kept, it fails with EPIPE.  (One handle for each server
 * that died.)  The name service forgets a name whose server is gone, so
 * the name is missing until the new server is registered.
 */
bool ns_service_lost(int *cache, int h, const char *name)
{
	__atomic_compare_exchange_n(cache, &h, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
	for (int i = 0; i < LOST_TRIES; i++) {
		int r = ns_service(cache, name, false);
		if (r >= 0)
			return true;
		if (r != -ENOENT)
			return false;
		sys_sleep(LOST_WAIT);
	}
	return false;
}

int ns_register(const char *name, int handle)
{
	if (!__ns_handle)
		return -ENOENT;
	struct ipc_msg m = { .tag = NS_REGISTER | IPC_TAG_HANDLE, .w = { 0, 0, 0, handle },
			     .sbuf = name, .slen = strlen(name) };
	return ipc_rpc(__ns_handle, &m);
}

int ns_list(int i, char *buf, size_t len)
{
	if (!__ns_handle)
		return -ENOENT;
	struct ipc_msg m = { .tag = NS_LIST, .w = { i } };
	long r = ipc_rpc_str(__ns_handle, &m, buf, len);
	return r < 0 ? r : 0;
}

int spawn_server(const void *image, size_t len, char *const argv[],
		 const struct spawn_opts *opts, int *ep)
{
	struct spawn_opts o = opts ? *opts : (struct spawn_opts){ 0 };
	struct ipc_msg m = { 0 };
	int boot = sys_endpoint_create();
	if (boot < 0)
		return boot;
	/* Give the child a badged copy, so it cannot mint badges of its own. */
	o.boot = sys_handle_dup(boot, BADGE_SERVICE);
	int proc = spawn_image(image, len, argv, NULL, &o);
	sys_handle_close(o.boot);
	if (proc < 0)
		goto out;

	/*
	 * Wait for the announcement, or for the child's death, saying so
	 * now and then on our standard error if that takes long: on a real
	 * machine a driver may wait for hardware that never answers, and
	 * the system would stop starting without a word.
	 */
	sys_proc_watch(proc, boot, 1);
	long r;
	for (unsigned waited = 0;; waited += SLOW_START) {
		r = ipc_recv_until(boot, sys_clock() + SLOW_START * 1000000000ull, &m);
		if (r != -ETIMEDOUT)
			break;
		if (argv && argv[0])
			fprintf(stderr, "%s: not started after %u seconds: still waiting\n",
				argv[0], waited + SLOW_START);
	}
	if (r < 0 || IPC_LABEL(m.tag) != SRV_ANNOUNCE || !(m.tag & IPC_TAG_HANDLE)) {
		if (r == 0 && m.token) {
			m = (struct ipc_msg){ .w = { -EPROTO } };
			ipc_reply(m.token, &m);
		}
		sys_proc_kill(proc);
		proc_wait(proc);
		proc = r < 0 ? r : -ECHILD;
		goto out;
	}
	*ep = m.w[3];
	uint64_t token = m.token;
	m = (struct ipc_msg){ 0 };
	ipc_reply(token, &m);
out:
	sys_handle_close(boot);
	return proc;
}

int spawnv_server(const char *path, char *const argv[], const struct spawn_opts *opts, int *ep)
{
	void *image;
	size_t len;
	int r = __read_file(path, &image, &len);
	if (r < 0)
		return r;
	r = spawn_server(image, len, argv, opts, ep);
	free(image);
	return r;
}
