/* Writing servers: the server loop and start-up (see <inix/server.h>). */
#include <errno.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "../gen/fd.h"

/*
 * Reply to 'token' (if not 0) with *m, closing a handle sent with it,
 * then wait for the next message on ep, received into buf.
 */
static long reply_recv(uint64_t token, int ep, struct ipc_msg *m, void *buf, size_t max)
{
	int sent = token && (m->tag & IPC_TAG_HANDLE) ? (int)m->w[3] : 0;
	m->rbuf = buf;
	m->rmax = max;
	m->sbuf = token ? m->sbuf : NULL;
	m->slen = token ? m->slen : 0;
	long r = ipc_reply_recv(token, ep, m);
	if (sent)
		sys_handle_close(sent);
	return r;
}

int server_take_handle(struct ipc_msg *req)
{
	if (!(req->tag & IPC_TAG_HANDLE))
		return -EBADF;
	req->tag &= ~IPC_TAG_HANDLE;
	return req->w[3];
}

void server_run(int ep, void *buf, size_t max, server_fn *fn)
{
	struct ipc_msg m = { 0 };
	uint64_t token = 0;

	for (;;) {
		if (reply_recv(token, ep, &m, buf, max) < 0) {
			token = 0;      /* the caller is gone: nobody to answer */
			m = (struct ipc_msg){ 0 };
			continue;
		}
		struct ipc_msg req = m;
		m = (struct ipc_msg){ 0 };
		long r = fn(&req, buf, &m);
		if (req.tag & IPC_TAG_HANDLE)
			sys_handle_close(req.w[3]);     /* sent, and not taken */
		token = req.token;
		if (r == SERVER_DEFER || !token) {
			token = 0;      /* answered later, or a notification */
			m = (struct ipc_msg){ 0 };
		} else {
			m.w[0] = r;
		}
	}
}

int server_announce(int ep)
{
	if (!__boot_handle)
		return -ENOENT;
	int h = sys_handle_dup(ep, BADGE_SERVICE);
	if (h < 0)
		return h;
	struct ipc_msg m = { .tag = SRV_ANNOUNCE | IPC_TAG_HANDLE, .w = { 0, 0, 0, h } };
	long r = ipc_call(__boot_handle, &m);
	sys_handle_close(h);
	sys_handle_close(__boot_handle);
	__boot_handle = 0;
	return r;
}
