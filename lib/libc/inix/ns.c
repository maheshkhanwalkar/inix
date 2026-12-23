/* The name service and starting servers (see <inix/server.h>). */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "../gen/fd.h"

int ns_lookup(const char *name, bool wait)
{
	if (!__ns_handle)
		return -ENOENT;
	struct ipc_msg m = { .tag = NS_LOOKUP, .w = { wait }, .sbuf = name, .slen = strlen(name) };
	long r = ipc_rpc(__ns_handle, &m);
	return r < 0 ? r : (int)m.w[3];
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
	if (len == 0)
		return -EINVAL;
	struct ipc_msg m = { .tag = NS_LIST, .w = { i }, .rbuf = buf, .rmax = len - 1 };
	long r = ipc_rpc(__ns_handle, &m);
	if (r < 0)
		return r;
	buf[m.rlen] = '\0';
	return 0;
}

void ns_set_handle(int handle)
{
	__ns_handle = handle;
}

int handle_open(int handle, int flags)
{
	struct ofile *of = __ofile_new(OF_FILE, handle, flags);
	int fd = __fd_install(of, 0);
	if (fd < 0) {
		free(of);
		errno = -fd;
		return -1;
	}
	return fd;
}

int fd_handle(int fd)
{
	struct ofile *of = __fd_get(fd);
	if (!of || (of->type != OF_FILE && of->type != OF_MEMOBJ) || !of->handle)
		return -EBADF;
	return of->handle;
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

	/* Wait for the announcement, or for the child's death. */
	sys_proc_watch(proc, boot, 1);
	long r = ipc_recv(boot, &m);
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
