/*
 * The name service: a table from names to handles.  Servers register
 * the (badged) handles clients should use; lookups get a copy.  A lookup
 * may wait for a name that is not registered yet, which keeps the boot
 * order simple: clients can start before the servers they need.
 *
 * It also takes INIT_REBOOT, which ends the system, and INIT_GUI, for
 * the display's login screen (see init.c).  Root may end the system,
 * and so may whoever has a handle badged BADGE_POWER: the greeter, so
 * that the login screen can power off and restart without being root.
 *
 * The table is shared with init's boot thread, which registers the
 * servers it starts; a spinlock protects it.  Only root may register:
 * clients trust what they look up (the disks, the authentication
 * server), so a user must not be able to put a name there first.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "init.h"

#define NAME_MAX_LEN 64

struct name {
	struct name *next;
	char name[NAME_MAX_LEN];
	int handle;
};

struct waiter {
	struct waiter *next;
	char name[NAME_MAX_LEN];
	uint64_t token;
};

static struct name *names;
static struct waiter *waiters;
static volatile int lock;

static void acquire(void)
{
	while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE))
		sys_yield();
}

static void release(void)
{
	__atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
}

static struct name *find(const char *name)
{
	for (struct name *n = names; n; n = n->next)
		if (strcmp(n->name, name) == 0)
			return n;
	return NULL;
}

static void reply_handle(uint64_t token, int handle)
{
	struct ipc_msg m = { .tag = IPC_TAG_HANDLE, .w = { 0, 0, 0, handle } };
	ipc_reply(token, &m);
}

/* Register (or replace) a name; takes over the handle. */
void ns_add(const char *name, size_t len, int handle)
{
	char key[NAME_MAX_LEN];

	if (len >= sizeof(key)) {
		sys_handle_close(handle);
		return;
	}
	memcpy(key, name, len);
	key[len] = '\0';

	acquire();
	struct name *n = find(key);
	if (n) {
		sys_handle_close(n->handle);
	} else if ((n = calloc(1, sizeof(*n)))) {
		strcpy(n->name, key);
		n->next = names;
		names = n;
	} else {
		release();
		sys_handle_close(handle);
		return;
	}
	n->handle = handle;

	/* Answer everyone who was waiting for this name. */
	for (struct waiter **wp = &waiters; *wp;) {
		struct waiter *w = *wp;
		if (strcmp(w->name, key) == 0) {
			reply_handle(w->token, handle);
			*wp = w->next;
			free(w);
		} else {
			wp = &w->next;
		}
	}
	release();
}

/* A handle to the named service in the reply, or SERVER_DEFER until it appears. */
static long lookup(const char *key, bool wait, uint64_t token, struct ipc_msg *reply)
{
	long r = 0;

	acquire();
	struct name *n = find(key);
	if (n) {
		/* A copy, since the name may be replaced before we reply. */
		int h = sys_handle_dup(n->handle, 0);
		if (h < 0) {
			r = h;
		} else {
			reply->tag = IPC_TAG_HANDLE;
			reply->w[3] = h;
		}
	} else if (wait) {
		struct waiter *w = calloc(1, sizeof(*w));
		if (w) {
			strcpy(w->name, key);
			w->token = token;
			w->next = waiters;
			waiters = w;
			r = SERVER_DEFER;
		} else {
			r = -ENOMEM;
		}
	} else {
		r = -ENOENT;
	}
	release();
	return r;
}

/* The i-th name (in no particular order), for listings. */
static long list(uint64_t i, struct ipc_msg *reply)
{
	static char out[NAME_MAX_LEN];
	long r = -ENOENT;

	acquire();
	for (struct name *n = names; n; n = n->next) {
		if (i-- == 0) {
			strcpy(out, n->name);
			reply->sbuf = out;
			reply->slen = strlen(out);
			r = 0;
			break;
		}
	}
	release();
	return r;
}

static bool caller_is_root(uint64_t token)
{
	struct ucred cr;
	return sys_ipc_cred(token, &cr) >= 0 && cr.uid == 0;
}

/* Names come as bulk data, which we terminate. */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	char *key = buf;

	if (req->tag & IPC_TAG_TRUNCATED)
		return -ENAMETOOLONG;
	key[req->rlen] = '\0';
	switch (IPC_LABEL(req->tag)) {
	case NS_REGISTER:
		if (!caller_is_root(req->token))
			return -EPERM;
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		ns_add(key, req->rlen, server_take_handle(req));
		return 0;
	case NS_LOOKUP:
		return lookup(key, req->w[0], req->token, reply);
	case NS_LIST:
		return list(req->w[0], reply);
	case INIT_REBOOT:
		if (!caller_is_root(req->token) && req->badge != BADGE_POWER)
			return -EPERM;
		return shutdown_system(req->w[0]);
	case INIT_GUI:
		return caller_is_root(req->token) ? login_window(req->w[0] != 0) : -EPERM;
	default:
		return -ENOSYS;
	}
}

void ns_serve(int ep)
{
	static char key[NAME_MAX_LEN];
	server_run(ep, key, sizeof(key) - 1, request);
}
