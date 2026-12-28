/* Writing servers: the server loop and start-up (see <inix/server.h>). */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "libc.h"

/*
 * Reply to 'token' (if not 0) with *m (a handle sent with it moves: the
 * kernel closes ours), then wait for the next message on ep, received
 * into buf, until 'deadline' (0: as long as it takes).
 */
static long reply_recv(uint64_t token, int ep, struct ipc_msg *m, void *buf, size_t max,
		       uint64_t deadline)
{
	long r;
	m->sbuf = token ? m->sbuf : NULL;
	m->slen = token ? m->slen : 0;
	if (!deadline) {
		m->rbuf = buf;
		m->rmax = max;
		r = ipc_reply_recv(token, ep, m);
	} else {
		if (token)
			ipc_reply(token, m);    /* (a caller gone is no matter) */
		*m = (struct ipc_msg){ .rbuf = buf, .rmax = max };
		r = ipc_recv_until(ep, deadline, m);
	}
	return r;
}

/*
 * The answer to the request fn is handling, when fn gives it with
 * server_reply() and puts the request aside.  Sent then, the reply would
 * make the caller runnable while we still run, and the scheduler would
 * wake another processor for it; held until fn returns, it goes with
 * the next receive (ipc_reply_recv), which switches straight to the
 * caller, as for an answer fn returns.  Only small answers are held: the
 * copy of a large one would cost more than it saves.
 *
 * Each thread that serves has its own, found as thread-specific data:
 * not as thread-local (__thread), which libc may not have (libc.so,
 * the dynamic linker as well, gives itself none).
 */
#define HELD_MAX 4096

struct held {
	uint64_t token;                 /* the request fn is handling (0: none) */
	bool full;                      /* its answer is here */
	long result;
	size_t len;
	char data[HELD_MAX];
};

static pthread_key_t held_key;
static pthread_once_t held_once = PTHREAD_ONCE_INIT;
static bool held_ready;

static void held_init(void)
{
	held_ready = pthread_key_create(&held_key, NULL) == 0;
}

/*
 * The caller of the request being handled is waiting for certain (the
 * kernel holds its signals back until we receive again), so a held
 * answer can be counted as given.  Only the caller's death stops it, and
 * then nobody is left to want it.
 */
long server_reply(uint64_t token, long result, const void *data, size_t len)
{
	pthread_once(&held_once, held_init);
	struct held *held = held_ready ? pthread_getspecific(held_key) : NULL;
	if (token && held && token == held->token && !held->full && len <= HELD_MAX) {
		held->full = true;
		held->result = result;
		held->len = len;
		if (len)
			memcpy(held->data, data, len);
		return 0;
	}
	struct ipc_msg m = { .w = { result }, .sbuf = data, .slen = len };
	return ipc_reply(token, &m);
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
	server_run_timer(ep, buf, max, fn, NULL);
}

void server_run_timer(int ep, void *buf, size_t max, server_fn *fn, server_tick_fn *tick)
{
	struct ipc_msg m = { 0 };
	uint64_t token = 0;
	struct held *held = malloc(sizeof(*held));      /* (for good: we never return) */

	pthread_once(&held_once, held_init);
	if (held && (!held_ready || pthread_setspecific(held_key, held) != 0)) {
		free(held);
		held = NULL;            /* (answers go as they come) */
	}
	if (held)
		held->token = 0;
	for (;;) {
		uint64_t deadline = tick ? tick(sys_clock()) : 0;
		if (reply_recv(token, ep, &m, buf, max, deadline) < 0) {
			token = 0;      /* the caller is gone: nobody to answer */
			m = (struct ipc_msg){ 0 };
			continue;
		}
		struct ipc_msg req = m;
		m = (struct ipc_msg){ 0 };
		if (held) {
			held->token = req.token;
			held->full = false;
		}
		long r = fn(&req, buf, &m);
		if (held)
			held->token = 0;
		if (req.tag & IPC_TAG_HANDLE)
			sys_handle_close(req.w[3]);     /* sent, and not taken */
		token = req.token;
		if (r == SERVER_DEFER && held && held->full) {
			m = (struct ipc_msg){ .w = { held->result }, .sbuf = held->data,
					      .slen = held->len };
		} else if (r == SERVER_DEFER || !token) {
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
